#include "Updater.h"
#include "Platform.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

namespace fs = std::filesystem;

namespace updater {

namespace {

constexpr const char* kBackupDir = ".update-backup";

std::string timestamp()
{
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

bool parseInt(const std::string& s, std::int64_t& out)
{
    if (s.empty())
        return false;
    try {
        std::size_t used = 0;
        out = std::stoll(s, &used);
        return used == s.size();
    } catch (...) {
        return false;
    }
}

using Manifest = std::map<std::string, std::string>;

Manifest readManifest(const fs::path& file)
{
    Manifest m;
    std::ifstream f(file, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.size() > 17 && line[16] == ' ')
            m[line.substr(17)] = line.substr(0, 16);
    }
    return m;
}

bool writeManifest(const fs::path& file, const Manifest& m)
{
    const fs::path tmp = platform::toPath(platform::fromPath(file) + ".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        for (const auto& [key, hash] : m)
            f << hash << ' ' << key << '\n';
        f.flush();
        if (!f)
            return false;
    }
    std::error_code ec;
    fs::rename(tmp, file, ec);
    return !ec;
}

std::string quoteForLog(const std::vector<std::string>& argv)
{
    std::string s;
    for (const auto& a : argv) {
        if (!s.empty())
            s += ' ';
        if (a.find_first_of(" \t\"") != std::string::npos)
            s += '"' + a + '"';
        else
            s += a;
    }
    return s;
}

const char* kUsage =
    "usage: emuleqt-updater --package <file> --format dmg|archive|inno --target <dir>\n"
    "  [--version X.Y.Z] [--sha256 <64-hex>] [--wait-pid <pid>]... [--wait-timeout <sec>]\n"
    "  [--keep-existing <relpath>]... [--keep-edited <relpath>]...\n"
    "  [--log <file>] [--result <file>]\n"
    "  [--launch <exe> [args...] --end]...\n";

} // namespace

// ---------------------------------------------------------------------------
// Logger
// ---------------------------------------------------------------------------

void Logger::setFile(fs::path path)
{
    m_path = std::move(path);
    std::error_code ec;
    if (m_path.has_parent_path())
        fs::create_directories(m_path.parent_path(), ec);
}

void Logger::line(const std::string& text)
{
    const std::string l = timestamp() + "  " + text + '\n';
    std::cerr << l;
    if (m_path.empty())
        return;
    std::ofstream f(m_path, std::ios::app | std::ios::binary);
    f << l;
}

// ---------------------------------------------------------------------------
// Updater
// ---------------------------------------------------------------------------

int Updater::run(const std::vector<std::string>& args)
{
    const std::string usageError = parseArgs(args, m_opts);
    if (!m_opts.logFile.empty())
        m_log.setFile(m_opts.logFile);
    m_log.line("emuleqt-updater pid " + std::to_string(platform::currentPid()) + ": "
               + quoteForLog(args));
    if (!usageError.empty()) {
        m_log.line("usage error: " + usageError);
        std::cerr << kUsage;
        return ExitUsage;
    }

    bool ok = false;
    if (!platform::waitForPids(m_opts.waitPids, std::chrono::seconds(m_opts.waitTimeoutSec), m_log)) {
        fail("timed out after " + std::to_string(m_opts.waitTimeoutSec)
             + " s waiting for the running processes to quit");
    } else {
        if (!m_opts.waitPids.empty()) {
            // file handles and the core lock go away a little after the exit
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        m_log.line("installing version " + m_opts.version + " into "
                   + platform::fromPath(m_opts.target));
        ok = install();
    }
    m_log.line(ok ? "install ok" : "install failed: " + m_error
                                       + (m_rolledBack ? " (rolled back)" : ""));
    writeResult(ok);
    runLaunches();
    m_log.line("done");
    return ok ? ExitOk : ExitFailed;
}

std::string Updater::parseArgs(const std::vector<std::string>& args, Options& opts)
{
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto value = [&](std::string& out) -> bool {
            if (i + 1 >= args.size())
                return false;
            out = args[++i];
            return true;
        };
        std::string v;
        if (a == "--launch") {
            std::vector<std::string> cmd;
            bool ended = false;
            while (++i < args.size()) {
                if (args[i] == "--end") {
                    ended = true;
                    break;
                }
                cmd.push_back(args[i]);
            }
            if (!ended)
                return "--launch without --end";
            if (cmd.empty() || cmd.front().empty())
                return "--launch without an executable";
            opts.launches.push_back(std::move(cmd));
            continue;
        }
        if (a != "--package" && a != "--format" && a != "--target" && a != "--version"
            && a != "--sha256" && a != "--wait-pid" && a != "--wait-timeout"
            && a != "--keep-existing" && a != "--keep-edited"
            && a != "--log" && a != "--result")
            return "unknown argument '" + a + "'";
        if (!value(v))
            return "missing value for " + a;
        if (a == "--package") {
            opts.package = platform::toPath(v);
        } else if (a == "--format") {
            if (v == "dmg")
                opts.format = PackageFormat::Dmg;
            else if (v == "archive")
                opts.format = PackageFormat::Archive;
            else if (v == "inno")
                opts.format = PackageFormat::Inno;
            else
                return "unknown format '" + v + "'";
        } else if (a == "--target") {
            opts.target = platform::toPath(v);
        } else if (a == "--version") {
            opts.version = v;
        } else if (a == "--sha256") {
            if (v.size() != 64 || !std::all_of(v.begin(), v.end(), [](unsigned char c) {
                    return std::isxdigit(c) != 0;
                })) {
                return "bad --sha256 '" + v + "'";
            }
            std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            opts.sha256 = std::move(v);
        } else if (a == "--wait-pid") {
            std::int64_t pid = 0;
            if (!parseInt(v, pid) || pid <= 0)
                return "bad pid '" + v + "'";
            opts.waitPids.push_back(pid);
        } else if (a == "--wait-timeout") {
            std::int64_t sec = 0;
            if (!parseInt(v, sec) || sec < 0 || sec > 86400)
                return "bad timeout '" + v + "'";
            opts.waitTimeoutSec = static_cast<int>(sec);
        } else if (a == "--keep-existing" || a == "--keep-edited") {
            fs::path p = platform::toPath(v).lexically_normal();
            if (p.is_absolute() || p.empty() || *p.begin() == "..")
                return "bad " + a + " '" + v + "'";
            (a == "--keep-existing" ? opts.keepExisting : opts.keepEdited).push_back(std::move(p));
        } else if (a == "--log") {
            opts.logFile = platform::toPath(v);
        } else if (a == "--result") {
            opts.resultFile = platform::toPath(v);
        }
    }
    if (opts.package.empty())
        return "--package missing";
    if (opts.format == PackageFormat::None)
        return "--format missing";
    if (opts.target.empty())
        return "--target missing";
    return {};
}

std::string Updater::jsonEscape(const std::string& s)
{
    std::string out;
    out.reserve(s.size() + 2);
    for (const char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                out += buf;
            } else {
                out += c; // UTF-8 passes through
            }
        }
    }
    return out;
}

bool Updater::isUnder(const fs::path& rel, const fs::path& base)
{
    auto r = rel.begin();
    for (const auto& part : base) {
        if (part.empty() || part == ".")
            continue;
        if (r == rel.end() || *r != part)
            return false;
        ++r;
    }
    return true;
}

std::string Updater::fileHash(const fs::path& file)
{
    std::ifstream f(file, std::ios::binary);
    if (!f)
        return {};
    std::uint64_t h = 0xcbf29ce484222325ull;
    std::vector<char> buf(65536);
    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        for (std::streamsize i = 0; i < f.gcount(); ++i) {
            h ^= static_cast<unsigned char>(buf[static_cast<std::size_t>(i)]);
            h *= 0x100000001b3ull;
        }
    }
    if (f.bad())
        return {};
    char out[17];
    std::snprintf(out, sizeof out, "%016llx", static_cast<unsigned long long>(h));
    return out;
}

std::string Updater::fileSha256(const fs::path& file)
{
    std::ifstream f(file, std::ios::binary);
    if (!f)
        return {};

    static constexpr std::array<std::uint32_t, 64> k = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };

    std::array<std::uint32_t, 8> state = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    auto rotr = [](std::uint32_t x, unsigned n) -> std::uint32_t {
        return (x >> n) | (x << (32u - n));
    };

    auto compress = [&](const std::uint8_t block[64]) {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24)
                 | (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16)
                 | (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8)
                 | static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        auto [a, b, c, d, e, fn, g, h] = state;
        for (std::size_t i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & fn) ^ ((~e) & g);
            const std::uint32_t t1 = h + S1 + ch + k[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            h = g; g = fn; fn = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += fn; state[6] += g; state[7] += h;
    };

    std::uint8_t tail[64]{};
    std::size_t tailLen = 0;
    std::uint64_t totalBits = 0;
    std::vector<char> buf(65536);

    while (f) {
        f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = static_cast<std::size_t>(f.gcount());
        totalBits += static_cast<std::uint64_t>(got) * 8u;
        std::size_t offset = 0;
        if (tailLen > 0) {
            const std::size_t take = std::min(64 - tailLen, got);
            std::memcpy(tail + tailLen, buf.data(), take);
            tailLen += take;
            offset += take;
            if (tailLen == 64) {
                compress(tail);
                tailLen = 0;
            }
        }
        while (offset + 64 <= got) {
            compress(reinterpret_cast<const std::uint8_t*>(buf.data() + offset));
            offset += 64;
        }
        if (offset < got) {
            tailLen = got - offset;
            std::memcpy(tail, buf.data() + offset, tailLen);
        }
    }
    if (f.bad())
        return {};

    tail[tailLen++] = 0x80u;
    if (tailLen > 56) {
        std::memset(tail + tailLen, 0, 64 - tailLen);
        compress(tail);
        tailLen = 0;
    }
    std::memset(tail + tailLen, 0, 56 - tailLen);
    for (int i = 0; i < 8; ++i)
        tail[56 + i] = static_cast<std::uint8_t>((totalBits >> ((7 - i) * 8)) & 0xffu);
    compress(tail);

    std::string hex;
    hex.reserve(64);
    for (const std::uint32_t word : state) {
        char part[9];
        std::snprintf(part, sizeof part, "%08x", word);
        hex += part;
    }
    return hex;
}

// ---------------------------------------------------------------------------
// private
// ---------------------------------------------------------------------------

bool Updater::install()
{
    std::error_code ec;
    if (!fs::is_regular_file(m_opts.package, ec)) {
        fail("package not found: " + platform::fromPath(m_opts.package));
        return false;
    }
    if (!m_opts.sha256.empty()) {
        const std::string actual = fileSha256(m_opts.package);
        if (actual.empty() || actual != m_opts.sha256) {
            fail("package SHA-256 mismatch (expected " + m_opts.sha256
                 + ", got " + (actual.empty() ? std::string("<unreadable>") : actual) + ")");
            return false;
        }
    }
    switch (m_opts.format) {
    case PackageFormat::Dmg: return installDmg();
    case PackageFormat::Archive: return installArchive();
    case PackageFormat::Inno: return installInno();
    case PackageFormat::None: break;
    }
    fail("no format");
    return false;
}

bool Updater::installArchive()
{
    std::error_code ec;
    if (!fs::is_directory(m_opts.target, ec)) {
        fail("target is not a directory: " + platform::fromPath(m_opts.target));
        return false;
    }
    fs::path base = m_opts.package.parent_path();
    if (base.empty())
        base = fs::current_path(ec);
    fs::path staging;
    if (!platform::makeTempDir(base, ".emuleqt-staging-", staging)) {
        fail("cannot create staging dir in " + platform::fromPath(base));
        return false;
    }
    m_log.line("extracting to " + platform::fromPath(staging));
    const int rc = platform::runProcess(
        {platform::systemTar(), "-xf", platform::fromPath(m_opts.package), "-C", platform::fromPath(staging)},
        m_log);
    bool ok = false;
    if (rc != 0) {
        fail("extracting the package failed (tar exit " + std::to_string(rc) + ")");
    } else {
        // tarball has a top eMuleQt/, the zip may have eMule/
        fs::path root = staging;
        std::vector<fs::directory_entry> top;
        for (const auto& e : fs::directory_iterator(staging, ec))
            top.push_back(e);
        if (top.size() == 1 && top.front().is_directory(ec) && !top.front().is_symlink(ec))
            root = top.front().path();
        if (top.empty())
            fail("package is empty");
        else
            ok = overlay(root);
    }
    fs::remove_all(staging, ec);
    if (ec)
        m_log.line("could not remove staging dir: " + ec.message());
    return ok;
}

bool Updater::installDmg()
{
#ifdef __APPLE__
    std::error_code ec;
    const fs::path& target = m_opts.target;
    const fs::path newApp = platform::toPath(platform::fromPath(target) + ".new");
    const fs::path oldApp = platform::toPath(platform::fromPath(target) + ".old");

    // a crash between the two renames left only .old
    if (!fs::exists(fs::symlink_status(target, ec)) && fs::exists(fs::symlink_status(oldApp, ec))) {
        m_log.line("restoring leftover " + platform::fromPath(oldApp));
        fs::rename(oldApp, target, ec);
    }
    fs::remove_all(newApp, ec);
    fs::remove_all(oldApp, ec);

    fs::path mnt;
    if (!platform::makeTempDir(fs::temp_directory_path(ec), "emuleqt-dmg-", mnt)) {
        fail("cannot create mount point");
        return false;
    }
    const std::string mntStr = platform::fromPath(mnt);
    if (platform::runProcess({"/usr/bin/hdiutil", "attach", "-nobrowse", "-readonly", "-noautoopen",
                              "-mountpoint", mntStr, platform::fromPath(m_opts.package)}, m_log) != 0) {
        fail("hdiutil attach failed");
        fs::remove(mnt, ec);
        return false;
    }

    bool ok = false;
    bool moved = false;
    do {
        std::vector<fs::path> apps;
        for (const auto& e : fs::directory_iterator(mnt, ec)) {
            if (e.path().extension() == ".app" && e.is_directory(ec) && !e.is_symlink(ec))
                apps.push_back(e.path());
        }
        if (apps.size() != 1) {
            fail("expected one .app in the image, found " + std::to_string(apps.size()));
            break;
        }
        m_log.line("copying " + platform::fromPath(apps.front()));
        if (platform::runProcess({"/usr/bin/ditto", platform::fromPath(apps.front()),
                                  platform::fromPath(newApp)}, m_log) != 0) {
            fail("ditto failed");
            break;
        }
        // before the swap, so the old app stays; releases are signed ad hoc, no Team ID to ask for
        if (platform::runProcess({"/usr/bin/codesign", "--verify", "--deep", "--strict",
                                  platform::fromPath(newApp)}, m_log) != 0) {
            fail("the new app's code signature is not valid");
            break;
        }
        if (fs::exists(fs::symlink_status(target, ec))) {
            fs::rename(target, oldApp, ec);
            if (ec) {
                fail("cannot move the old app aside: " + ec.message());
                break;
            }
            moved = true;
        }
        fs::rename(newApp, target, ec);
        if (ec) {
            fail("cannot move the new app in place: " + ec.message());
            break;
        }
        ok = true;
    } while (false);

    if (ok) {
        platform::runProcess({"/usr/bin/xattr", "-dr", "com.apple.quarantine",
                              platform::fromPath(target)}, m_log);
        fs::remove_all(oldApp, ec);
        if (ec)
            m_log.line("could not remove " + platform::fromPath(oldApp) + ": " + ec.message());
    } else {
        if (moved) {
            fs::remove_all(target, ec);
            fs::rename(oldApp, target, ec);
            if (ec)
                m_log.line("ROLLBACK FAILED, old app left at " + platform::fromPath(oldApp) + ": " + ec.message());
            m_rolledBack = true;
        }
        fs::remove_all(newApp, ec);
    }

    if (platform::runProcess({"/usr/bin/hdiutil", "detach", mntStr}, m_log) != 0) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        platform::runProcess({"/usr/bin/hdiutil", "detach", "-force", mntStr}, m_log);
    }
    fs::remove(mnt, ec);
    return ok;
#else
    fail("dmg packages are only supported on macOS");
    return false;
#endif
}

bool Updater::installInno()
{
#ifdef _WIN32
    std::string error;
    if (!platform::runInnoSetup(m_opts.package, m_log, error)) {
        fail(error);
        return false;
    }
    return true;
#else
    fail("inno packages are only supported on Windows");
    return false;
#endif
}

// Copies the tree at from onto the target; files already there move to
// .update-backup first so a failure can put everything back.
bool Updater::overlay(const fs::path& from)
{
    const fs::path& target = m_opts.target;
    const fs::path backup = target / kBackupDir;
    std::error_code ec;
    if (fs::exists(fs::symlink_status(backup, ec))) {
        m_log.line("removing stale " + platform::fromPath(backup));
        fs::remove_all(backup, ec);
    }

    struct Change {
        fs::path rel;
        bool backedUp;
    };
    std::vector<Change> changes;
    std::vector<fs::path> newDirs;
    int replaced = 0, added = 0, kept = 0, edited = 0;
    bool ok = true;

    // --keep-edited: what the last update installed vs. what this one does
    std::map<fs::path, Manifest> oldManifests, newManifests;
    for (const auto& dir : m_opts.keepEdited) {
        oldManifests[dir] = readManifest(target / dir / kManifestName);
        newManifests[dir];
    }
    enum class Sidecar { Bak, New };
    std::vector<std::pair<fs::path, Sidecar>> sidecars;

    auto keptPath = [this](const fs::path& rel) {
        for (const auto& k : m_opts.keepExisting)
            if (isUnder(rel, k))
                return true;
        return false;
    };

    fs::recursive_directory_iterator it(from, ec);
    if (ec) {
        fail("cannot read staging dir: " + ec.message());
        return false;
    }
    for (fs::recursive_directory_iterator end; it != end; it.increment(ec)) {
        if (ec) {
            fail("walking the staging dir: " + ec.message());
            ok = false;
            break;
        }
        const fs::path src = it->path();
        const fs::path rel = src.lexically_relative(from);
        const fs::path dst = target / rel;
        const auto st = it->symlink_status(ec);
        if (isUnder(rel, kBackupDir)) {
            if (fs::is_directory(st))
                it.disable_recursion_pending();
            continue;
        }
        std::error_code dec;
        const auto dstSt = fs::symlink_status(dst, dec);
        const bool dstExists = fs::exists(dstSt);

        if (fs::is_directory(st)) {
            if (!dstExists) {
                fs::create_directory(dst, ec);
                if (ec) {
                    fail("cannot create " + platform::fromPath(dst) + ": " + ec.message());
                    ok = false;
                    break;
                }
                newDirs.push_back(dst);
            } else if (!fs::is_directory(fs::status(dst, dec))) {
                fail("not a directory in target: " + platform::fromPath(rel));
                ok = false;
                break;
            }
            continue;
        }
        if (!fs::is_regular_file(st) && !fs::is_symlink(st)) {
            m_log.line("skipping special file " + platform::fromPath(rel));
            continue;
        }
        if (dstExists && keptPath(rel)) {
            ++kept;
            continue;
        }
        // unedited files are ours to replace; edits stay, the update goes to .new
        const fs::path* edDir = fs::is_regular_file(st) ? editedDirFor(rel) : nullptr;
        std::string edKey, srcHash;
        if (edDir) {
            edKey = platform::fromPath(rel.lexically_relative(*edDir));
            std::ranges::replace(edKey, '\\', '/');
            srcHash = fileHash(src);
            if (dstExists && fs::is_regular_file(dstSt)) {
                const std::string live = fileHash(dst);
                const Manifest& old = oldManifests[*edDir];
                const auto rec = old.find(edKey);
                if (!live.empty() && live == srcHash) {
                    newManifests[*edDir][edKey] = srcHash;
                    ++kept;
                    continue;
                }
                if (rec != old.end() && rec->second != live) {
                    newManifests[*edDir][edKey] = rec->second;
                    sidecars.emplace_back(rel, Sidecar::New);
                    ++edited;
                    continue;
                }
                if (rec == old.end())   // no record (older version): adopt, theirs to .bak
                    sidecars.emplace_back(rel, Sidecar::Bak);
            }
        }
        bool backedUp = false;
        if (dstExists) {
            if (fs::is_directory(dstSt)) {
                fail("directory in the way of " + platform::fromPath(rel));
                ok = false;
                break;
            }
            const fs::path bak = backup / rel;
            fs::create_directories(bak.parent_path(), ec);
            if (!ec)
                fs::rename(dst, bak, ec);
            if (ec) {
                fail("cannot move aside " + platform::fromPath(dst) + ": " + ec.message());
                ok = false;
                break;
            }
            backedUp = true;
        }
        changes.push_back({rel, backedUp});
        if (fs::is_symlink(st)) {
            const fs::path linkTarget = fs::read_symlink(src, ec);
            if (ec) {
                fail("cannot read symlink " + platform::fromPath(rel) + ": " + ec.message());
                ok = false;
                break;
            }
            const fs::path resolved = (rel.parent_path() / linkTarget).lexically_normal();
            if (linkTarget.is_absolute()
                || linkTarget.has_root_path()
                || linkTarget.has_root_name()
                || linkTarget.has_root_directory()
                || resolved.is_absolute()
                || resolved.has_root_path()
                || (!resolved.empty() && *resolved.begin() == "..")
                || leavesTree(src, linkTarget, from)
                // again among what is installed: a link of an older version may lead elsewhere
                || leavesTree(dst, linkTarget, target)) {
                fail("unsafe symlink target in package: " + platform::fromPath(rel)
                     + " -> " + platform::fromPath(linkTarget));
                ok = false;
                break;
            }
            fs::copy_symlink(src, dst, ec);
        } else {
            fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
            if (!ec)
                fs::permissions(dst, fs::status(src).permissions(), fs::perm_options::replace, ec);
        }
        if (ec) {
            fail("cannot copy " + platform::fromPath(rel) + ": " + ec.message());
            ok = false;
            break;
        }
        backedUp ? ++replaced : ++added;
        if (edDir && !srcHash.empty())
            newManifests[*edDir][edKey] = srcHash;
    }

    if (ok) {
        // best effort from here: the install itself succeeded
        for (const auto& [rel, kind] : sidecars) {
            const bool isNew = kind == Sidecar::New;
            const fs::path side = platform::toPath(platform::fromPath(target / rel) + (isNew ? ".new" : ".bak"));
            fs::copy_file(isNew ? from / rel : backup / rel, side, fs::copy_options::overwrite_existing, ec);
            if (ec)
                m_log.line("cannot write " + platform::fromPath(side) + ": " + ec.message());
            else if (isNew)
                m_log.line(platform::fromPath(rel) + " has local edits, kept; update is in .new");
            else
                m_log.line(platform::fromPath(rel) + " replaced, previous copy in .bak");
        }
        for (const auto& [dir, m] : newManifests) {
            const fs::path file = target / dir / kManifestName;
            if (fs::is_directory(target / dir, ec) && !writeManifest(file, m))
                m_log.line("cannot write " + platform::fromPath(file));
        }
        m_log.line("overlay: " + std::to_string(replaced) + " replaced, " + std::to_string(added)
                   + " added, " + std::to_string(kept) + " kept"
                   + (edited ? ", " + std::to_string(edited) + " edited kept" : std::string()));
        fs::remove_all(backup, ec);
        return true;
    }

    m_log.line("rolling back " + std::to_string(changes.size()) + " files");
    bool clean = true;
    for (auto c = changes.rbegin(); c != changes.rend(); ++c) {
        const fs::path dst = target / c->rel;
        fs::remove(dst, ec);
        if (c->backedUp) {
            fs::rename(backup / c->rel, dst, ec);
            if (ec) {
                clean = false;
                m_log.line("ROLLBACK FAILED for " + platform::fromPath(c->rel) + ": " + ec.message());
            }
        }
    }
    for (auto d = newDirs.rbegin(); d != newDirs.rend(); ++d)
        fs::remove(*d, ec);
    if (clean)
        fs::remove_all(backup, ec);
    else
        m_log.line("originals kept in " + platform::fromPath(backup));
    m_rolledBack = !changes.empty() || !newDirs.empty();
    return false;
}

void Updater::writeResult(bool ok)
{
    if (m_opts.resultFile.empty())
        return;
    const std::string json = std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"version\":\""
                             + jsonEscape(m_opts.version) + "\",\"error\":\"" + jsonEscape(m_error)
                             + "\",\"rolledBack\":" + (m_rolledBack ? "true" : "false") + "}\n";
    std::error_code ec;
    if (m_opts.resultFile.has_parent_path())
        fs::create_directories(m_opts.resultFile.parent_path(), ec);
    const fs::path tmp = platform::toPath(platform::fromPath(m_opts.resultFile) + ".tmp");
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f << json;
        f.flush();
        if (!f) {
            m_log.line("cannot write " + platform::fromPath(tmp));
            return;
        }
    }
    fs::rename(tmp, m_opts.resultFile, ec);
    if (ec)
        m_log.line("cannot write result file: " + ec.message());
}

void Updater::runLaunches()
{
    for (const auto& cmd : m_opts.launches) {
        std::string error;
        if (platform::launchDetached(cmd, error))
            m_log.line("launched " + quoteForLog(cmd));
        else
            m_log.line("launch failed: " + quoteForLog(cmd) + ": " + error);
    }
}

bool Updater::leavesTree(const fs::path& link, const fs::path& linkTarget, const fs::path& root)
{
    std::error_code ec;
    const fs::path top = fs::canonical(root, ec);
    if (ec)
        return true;
    // a folder the user linked elsewhere: the package's own check above decides
    const fs::path dir = fs::weakly_canonical(link.parent_path(), ec);
    if (ec)
        return true;
    if (const fs::path at = dir.lexically_relative(top); at.empty() || *at.begin() == "..")
        return false;
    const fs::path real = fs::weakly_canonical(dir / linkTarget, ec);
    if (ec)
        return true;   // a loop
    const fs::path rel = real.lexically_relative(top);
    return rel.empty() || *rel.begin() == "..";
}

const fs::path* Updater::editedDirFor(const fs::path& rel) const
{
    for (const auto& d : m_opts.keepEdited)
        if (isUnder(rel, d))
            return &d;
    return nullptr;
}

void Updater::fail(const std::string& error)
{
    m_log.line("error: " + error);
    if (m_error.empty())
        m_error = error;
}

} // namespace updater
