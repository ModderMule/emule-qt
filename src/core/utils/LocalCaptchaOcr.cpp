#include "LocalCaptchaOcr.h"

#include <QImage>

#ifdef EMULE_HAVE_LOCAL_OCR
#include "utils/Log.h"

#include <QFileInfo>
#include <QPainter>

#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#endif

namespace eMule::LocalCaptchaOcr {

#ifndef EMULE_HAVE_LOCAL_OCR

bool available() { return false; }
bool chatModel() { return false; }

QString solve(const QByteArray&, QString* error, int)
{
    if (error)
        *error = QStringLiteral("unavailable");
    return {};
}

QString solve(const QImage&, QString* error, int)
{
    return solve(QByteArray(), error);
}

#else

namespace {

// Model input: gray, 64 high, 0..1; 2 white px around first (best on the benchmark)
constexpr int kHeight = 64;
constexpr int kPad = 2;
constexpr int kMaxWidth = 1024;

// ddddocr CHARSET_OLD index of each letter and digit; every other class is masked
struct Class { int index; char ch; };
constexpr Class kClasses[] = {
    {6749, '0'}, {4410, '1'}, {78, '2'}, {7721, '3'}, {5806, '4'}, {6977, '5'}, {5961, '6'}, {409, '7'},
    {6979, '8'}, {2879, '9'}, {4771, 'A'}, {2203, 'B'}, {761, 'C'}, {687, 'D'}, {2525, 'E'}, {357, 'F'},
    {4488, 'G'}, {5554, 'H'}, {1614, 'I'}, {1583, 'J'}, {4666, 'K'}, {6672, 'L'}, {747, 'M'}, {6216, 'N'},
    {5418, 'O'}, {3930, 'P'}, {6601, 'Q'}, {7262, 'R'}, {6386, 'S'}, {5046, 'T'}, {7284, 'U'}, {5734, 'V'},
    {4810, 'W'}, {5225, 'X'}, {821, 'Y'}, {3963, 'Z'}, {7198, 'a'}, {1066, 'b'}, {1107, 'c'}, {5726, 'd'},
    {6257, 'e'}, {1638, 'f'}, {8119, 'g'}, {8196, 'h'}, {2041, 'i'}, {6185, 'j'}, {3072, 'k'}, {2089, 'l'},
    {4617, 'm'}, {4050, 'n'}, {6939, 'o'}, {5027, 'p'}, {7405, 'q'}, {806, 'r'}, {3466, 's'}, {7723, 't'},
    {2663, 'u'}, {1769, 'v'}, {7136, 'w'}, {6736, 'x'}, {6612, 'y'}, {4730, 'z'},
};
constexpr int kClassCount = 8210;
constexpr int kMaxLength = 16;

// Own CNN (tools/captcha-ocr-bench.local.d/train): chat captchas only, 4 position heads
// over kAlphabet. Input [n,1,52,112] ink 0..1; MFC 86x32 at (13,10), eMuleQt 104x48 at (4,2)
constexpr int kCnnHeight = 52;
constexpr int kCnnWidth = 112;
constexpr int kCnnLetters = 4;

struct Model {
    std::unique_ptr<Ort::Session> session;
    std::string input, output;
    QString error;
};

Ort::Env& env()
{
    static Ort::Env e{ORT_LOGGING_LEVEL_ERROR, "emuleocr"};
    return e;
}

/// Per step log-probabilities of blank (column 0) and each letter (case merged by max).
std::vector<std::vector<float>> letterScores(const float* data, int64_t steps, std::string_view letters)
{
    std::vector<std::vector<int>> classes(letters.size());
    for (const Class& c : kClasses) {
        const char up = (c.ch >= 'a' && c.ch <= 'z') ? char(c.ch - 'a' + 'A') : c.ch;
        if (const size_t at = letters.find(up); at != std::string_view::npos)
            classes[at].push_back(c.index);
    }
    std::vector<std::vector<float>> out(size_t(steps), std::vector<float>(letters.size() + 1));
    for (int64_t t = 0; t < steps; ++t) {
        const float* row = data + t * kClassCount;
        const float top = *std::max_element(row, row + kClassCount);
        double sum = 0;
        for (int i = 0; i < kClassCount; ++i)
            sum += std::exp(double(row[i] - top));
        const float lse = top + float(std::log(sum));
        out[size_t(t)][0] = row[0] - lse;
        for (size_t l = 0; l < letters.size(); ++l) {
            float best = -1e30f;
            for (const int cls : classes[l])
                best = std::max(best, row[cls] - lse);
            out[size_t(t)][l + 1] = best;
        }
    }
    return out;
}

/// Greedy CTC: best class per step, repeats and blanks collapsed.
QString greedy(const std::vector<std::vector<float>>& sc, std::string_view letters)
{
    QString text;
    size_t last = 0;
    for (const auto& row : sc) {
        const size_t best = size_t(std::max_element(row.begin(), row.end()) - row.begin());
        if (best != last && best != 0)
            text.append(QLatin1Char(letters[best - 1]));
        last = best;
    }
    return text;
}

/// Viterbi over CTC paths that collapse to exactly @p length letters.
QString exactLength(const std::vector<std::vector<float>>& sc, std::string_view letters, int length)
{
    constexpr float kNone = -1e30f;
    const size_t steps = sc.size();
    const size_t states = letters.size() + 1;   // 0 blank, 1+ letter
    const size_t len = size_t(length);
    if (steps < len)
        return {};
    // dp[k][s]: k letters so far, step ends in state s; back[t][k][s] = (k, s) before
    std::vector<std::vector<float>> dp(len + 1, std::vector<float>(states, kNone));
    std::vector<std::vector<std::vector<std::pair<uint8_t, uint8_t>>>> back(
        steps, std::vector<std::vector<std::pair<uint8_t, uint8_t>>>(len + 1, std::vector<std::pair<uint8_t, uint8_t>>(states)));
    dp[0][0] = sc[0][0];
    for (size_t s = 1; s < states && len > 0; ++s)
        dp[1][s] = sc[0][s];
    for (size_t t = 1; t < steps; ++t) {
        std::vector<std::vector<float>> next(len + 1, std::vector<float>(states, kNone));
        for (size_t k = 0; k <= len; ++k) {
            for (size_t s = 0; s < states; ++s) {
                const float v = dp[k][s];
                if (v <= kNone / 2)
                    continue;
                for (size_t s2 = 0; s2 < states; ++s2) {
                    // blank and a repeat of the same letter add none
                    const size_t k2 = (s2 == 0 || s2 == s) ? k : k + 1;
                    if (k2 > len)
                        continue;
                    const float nv = v + sc[t][s2];
                    if (nv > next[k2][s2]) {
                        next[k2][s2] = nv;
                        back[t][k2][s2] = {uint8_t(k), uint8_t(s)};
                    }
                }
            }
        }
        dp = std::move(next);
    }
    size_t s = size_t(std::max_element(dp[len].begin(), dp[len].end()) - dp[len].begin());
    if (dp[len][s] <= kNone / 2)
        return {};
    std::vector<size_t> path(steps);
    size_t k = len;
    for (size_t t = steps - 1; t > 0; --t) {
        path[t] = s;
        const auto [pk, ps] = back[t][k][s];
        k = pk;
        s = ps;
    }
    path[0] = s;
    QString text;
    size_t last = 0;
    for (const size_t st : path) {
        if (st != 0 && st != last)
            text.append(QLatin1Char(letters[st - 1]));
        last = st;
    }
    return text;
}

void load(Model& m, const QString& path)
{
    if (path.isEmpty()) {
        m.error = QStringLiteral("no model");
        return;
    }
    if (!QFileInfo::exists(path)) {
        m.error = QStringLiteral("no model");
        logError(QStringLiteral("Local captcha OCR: no model at %1").arg(path));
        return;
    }
    try {
        Ort::SessionOptions so;
        so.SetIntraOpNumThreads(1);
        so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
#ifdef _WIN32
        m.session = std::make_unique<Ort::Session>(env(), reinterpret_cast<const wchar_t*>(path.utf16()), so);
#else
        m.session = std::make_unique<Ort::Session>(env(), path.toUtf8().constData(), so);
#endif
        Ort::AllocatorWithDefaultOptions alloc;
        m.input = m.session->GetInputNameAllocated(0, alloc).get();
        m.output = m.session->GetOutputNameAllocated(0, alloc).get();
    } catch (const Ort::Exception& e) {
        m.session.reset();
        m.error = QStringLiteral("model");
        logError(QStringLiteral("Local captcha OCR: %1").arg(QString::fromUtf8(e.what())));
        return;
    }
    logInfo(QStringLiteral("Local captcha OCR: model loaded (%1)").arg(path));
}

QString envOr(const char* var, const char* built)
{
    const QString v = qEnvironmentVariable(var);
    return v.isEmpty() ? QString::fromUtf8(built) : v;
}

/// ddddocr common_old: any captcha
Model& model()
{
    static Model m;
    static std::once_flag once;
    std::call_once(once, [] { load(m, envOr("EMULE_LOCAL_OCR_MODEL", EMULE_LOCAL_OCR_MODEL)); });
    return m;
}

/// Own CNN: eMule chat captchas
Model& cnn()
{
    static Model m;
    static std::once_flag once;
#ifdef EMULE_LOCAL_OCR_CNN
    std::call_once(once, [] { load(m, envOr("EMULE_LOCAL_OCR_CNN", EMULE_LOCAL_OCR_CNN)); });
#else
    std::call_once(once, [] { load(m, qEnvironmentVariable("EMULE_LOCAL_OCR_CNN")); });
#endif
    return m;
}

/// One chat captcha through the CNN; empty if it fails.
QString solveCnn(Model& m, const QImage& image, bool qtChat)
{
    const QImage gray = image.convertToFormat(QImage::Format_Grayscale8);
    const int ox = qtChat ? 4 : 13, oy = qtChat ? 2 : 10;
    std::vector<float> input(size_t(kCnnWidth) * size_t(kCnnHeight), 0.0f);
    for (int y = 0; y < gray.height(); ++y) {
        const uchar* row = gray.constScanLine(y);
        for (int x = 0; x < gray.width(); ++x)
            input[size_t(y + oy) * size_t(kCnnWidth) + size_t(x + ox)] = 1.0f - row[x] / 255.0f;
    }
    const std::string_view all(kAlphabet);
    const std::string_view allowed = qtChat ? std::string_view(kAlphabetQt) : all;
    try {
        const auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const std::array<int64_t, 4> shape{1, 1, kCnnHeight, kCnnWidth};
        Ort::Value in = Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), shape.data(), shape.size());
        const char* inName = m.input.c_str();
        const char* outName = m.output.c_str();
        auto out = m.session->Run(Ort::RunOptions{nullptr}, &inName, &in, 1, &outName, 1);
        const std::vector<int64_t> dims = out.at(0).GetTensorTypeAndShapeInfo().GetShape();
        if (dims.size() != 3 || dims[1] != kCnnLetters || dims[2] != int64_t(all.size()))
            return {};
        const float* data = out.at(0).GetTensorData<float>();
        QString text;
        for (int i = 0; i < kCnnLetters; ++i) {
            const float* row = data + size_t(i) * all.size();
            int best = -1;
            for (size_t c = 0; c < all.size(); ++c)
                if (allowed.find(all[c]) != std::string_view::npos && (best < 0 || row[c] > row[size_t(best)]))
                    best = int(c);
            text.append(QLatin1Char(all[size_t(best)]));
        }
        return text;
    } catch (const Ort::Exception& e) {
        logDebug([&]() -> QString { return QStringLiteral("Local captcha OCR (cnn): %1").arg(QString::fromUtf8(e.what())); });
        return {};
    }
}

QString fail(QString* error, const QString& why)
{
    if (error)
        *error = why;
    return {};
}

} // namespace

bool available()
{
    return cnn().session != nullptr || model().session != nullptr;
}

bool chatModel()
{
    return cnn().session != nullptr;
}

QString solve(const QByteArray& image, QString* error, int length)
{
    QImage img;
    if (image.isEmpty() || !img.loadFromData(image))
        return fail(error, QStringLiteral("bad"));
    return solve(img, error, length);
}

QString solve(const QImage& image, QString* error, int length)
{
    if (image.isNull() || image.height() < 8 || image.width() < 8 || length < 0 || length > kMaxLength)
        return fail(error, QStringLiteral("bad"));
    // chat captchas: 4 letters; eMuleQt's own (104x48) never hold I or 1
    const bool mfcChat = image.size() == QSize(86, 32);
    const bool qtChat = image.size() == QSize(104, 48);
    if (length == 0 && (mfcChat || qtChat))
        length = 4;
    if ((mfcChat || qtChat) && length == kCnnLetters) {
        if (Model& c = cnn(); c.session) {
            if (QString text = solveCnn(c, image, qtChat); !text.isEmpty())
                return text;
        }
    }
    Model& m = model();
    if (!m.session)
        return fail(error, m.error);
    const std::string_view letters = qtChat ? std::string_view(kAlphabetQt) : std::string_view(kAlphabet);

    // white under any alpha (ddddocr png_fix), white pad, gray, 64 high
    QImage canvas(image.width() + 2 * kPad, image.height() + 2 * kPad, QImage::Format_RGB32);
    canvas.fill(Qt::white);
    {
        QPainter p(&canvas);
        p.drawImage(kPad, kPad, image);
    }
    const int width = qBound(8, qRound(canvas.width() * double(kHeight) / canvas.height()), kMaxWidth);
    const QImage gray = canvas.convertToFormat(QImage::Format_Grayscale8)
                            .scaled(width, kHeight, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    std::vector<float> input(size_t(width) * size_t(kHeight));
    for (int y = 0; y < kHeight; ++y) {
        const uchar* row = gray.constScanLine(y);
        for (int x = 0; x < width; ++x)
            input[size_t(y) * size_t(width) + size_t(x)] = row[x] / 255.0f;
    }

    try {
        const auto mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        const std::array<int64_t, 4> shape{1, 1, kHeight, width};
        Ort::Value in = Ort::Value::CreateTensor<float>(mem, input.data(), input.size(), shape.data(), shape.size());
        const char* inName = m.input.c_str();
        const char* outName = m.output.c_str();
        auto out = m.session->Run(Ort::RunOptions{nullptr}, &inName, &in, 1, &outName, 1);
        const std::vector<int64_t> dims = out.at(0).GetTensorTypeAndShapeInfo().GetShape();
        // [T, 1, C] or [1, T, C]
        if (dims.size() != 3 || dims[2] != kClassCount || (dims[0] != 1 && dims[1] != 1))
            return fail(error, QStringLiteral("model"));
        const int64_t steps = dims[1] == 1 ? dims[0] : dims[1];
        const float* data = out.at(0).GetTensorData<float>();

        const auto scores = letterScores(data, steps, letters);
        const QString text = length > 0 ? exactLength(scores, letters, length) : greedy(scores, letters);
        if (text.isEmpty())
            return fail(error, QStringLiteral("unsolved"));
        return text;
    } catch (const Ort::Exception& e) {
        logDebug([&]() -> QString { return QStringLiteral("Local captcha OCR: %1").arg(QString::fromUtf8(e.what())); });
        return fail(error, QStringLiteral("failed"));
    }
}

#endif

} // namespace eMule::LocalCaptchaOcr
