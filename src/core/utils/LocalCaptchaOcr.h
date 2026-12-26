#pragma once

// Local captcha OCR on ONNX Runtime, no network, no cost: an own small CNN for eMule
// chat captchas (if built in), ddddocr's common_old model for the rest.
// Only built with EMULE_LOCAL_OCR (CMake, off by default and in CI); otherwise
// available() is false and solve() returns nothing.
// Benchmark and choice: docs/local-captcha-ocr.local.md

#include <QByteArray>
#include <QString>

class QImage;

namespace eMule::LocalCaptchaOcr {

/// Letters the answer may hold: the MFC captcha set, which holds eMuleQt's too.
inline constexpr char kAlphabet[] = "ABCDEFGHIJKLMNPQRSTUVWXYZ123456789";
/// eMuleQt's own captcha set (UpDownClient::generateCaptchaText): no I, no 1
inline constexpr char kAlphabetQt[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

/// Built in and the model loads (loaded on the first call).
[[nodiscard]] bool available();
/// The chat captcha CNN is built in and loads (else ddddocr reads those too).
[[nodiscard]] bool chatModel();

/// Reads one captcha (BMP/PNG/JPEG/GIF bytes, or an image). Blocks ~10 ms, any thread.
/// Upper case, only kAlphabet letters; empty with @p error set on failure.
/// @p length > 0: exactly that many letters (best CTC path of that length); 0 = any,
/// except an eMule chat captcha's size (MFC 86x32, eMuleQt 104x48) means 4.
[[nodiscard]] QString solve(const QByteArray& image, QString* error = nullptr, int length = 0);
[[nodiscard]] QString solve(const QImage& image, QString* error = nullptr, int length = 0);

} // namespace eMule::LocalCaptchaOcr
