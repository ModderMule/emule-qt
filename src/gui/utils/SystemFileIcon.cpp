/// @file SystemFileIcon.cpp
/// @brief The desktop's own icon for a file extension — implementation.

#include "utils/SystemFileIcon.h"

#include <QImage>
#include <QPixmap>
#include <QScopeGuard>

#if defined(Q_OS_WIN)
#include <windows.h>
#include <objbase.h>    // these two: not in windows.h with WIN32_LEAN_AND_MEAN
#include <shellapi.h>
#ifdef _MSC_VER
#pragma comment(lib, "ole32.lib")
#endif
#elif defined(Q_OS_MACOS)
#include <CoreGraphics/CoreGraphics.h>
#include <CoreServices/CoreServices.h>
#include <objc/message.h>
#include <objc/runtime.h>
#else
#include <QMimeDatabase>
#endif

namespace eMule {

#if defined(Q_OS_WIN)

namespace {

/// By attributes only, as MFC: the shell looks at the extension, not for the file
bool shellInfo(const QString& ext, UINT flags, SHFILEINFOW& info)
{
    const std::wstring name = QString(QStringLiteral("x.") + ext).toStdWString();
    return SHGetFileInfoW(name.c_str(), FILE_ATTRIBUTE_NORMAL, &info, sizeof(info),
                          SHGFI_USEFILEATTRIBUTES | flags) != 0;
}

} // namespace

QIcon systemIconForExtension(const QString& ext)
{
    // SHGetFileInfo needs COM; only Qt's windows platform plugin has it on already
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const auto comOff = qScopeGuard([com] {
        if (SUCCEEDED(com))
            CoUninitialize();
    });

    // the blank page of an extension nobody registered
    static const int unknownIndex = [] {
        SHFILEINFOW info{};
        return shellInfo(QStringLiteral("emuleqtunknown"), SHGFI_SYSICONINDEX | SHGFI_SMALLICON, info)
                   ? info.iIcon : -1;
    }();

    QIcon icon;
    for (const UINT size : {UINT(SHGFI_SMALLICON), UINT(SHGFI_LARGEICON)}) {
        SHFILEINFOW info{};
        if (!shellInfo(ext, SHGFI_ICON | SHGFI_SYSICONINDEX | size, info) || !info.hIcon)
            continue;
        const QImage image = QImage::fromHICON(info.hIcon);
        DestroyIcon(info.hIcon);
        if (size == SHGFI_SMALLICON && info.iIcon == unknownIndex)
            return {};
        if (!image.isNull())
            icon.addPixmap(QPixmap::fromImage(image));
    }
    return icon;
}

#elif defined(Q_OS_MACOS)

namespace {

// LaunchServices' UTI calls: deprecated, still the only C API (as in FileAssociation.cpp)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

/// A type some app declared, or an app that opens the bare extension
bool isRegistered(CFStringRef ext)
{
    const CFStringRef uti = UTTypeCreatePreferredIdentifierForTag(kUTTagClassFilenameExtension, ext, nullptr);
    if (!uti)
        return false;
    bool known = !UTTypeIsDynamic(uti);
    if (!known) {
        if (const CFStringRef app = LSCopyDefaultRoleHandlerForContentType(uti, kLSRolesAll)) {
            known = true;
            CFRelease(app);
        }
    }
    CFRelease(uti);
    return known;
}

#pragma clang diagnostic pop

QImage imageOf(CGImageRef cg, int px)
{
    QImage image(px, px, QImage::Format_ARGB32_Premultiplied);
    image.fill(Qt::transparent);
    const CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    const CGContextRef ctx = CGBitmapContextCreate(image.bits(), size_t(px), size_t(px), 8,
                                                   size_t(image.bytesPerLine()), space,
                                                   uint32_t(kCGImageAlphaPremultipliedFirst) | uint32_t(kCGBitmapByteOrder32Host));
    CGColorSpaceRelease(space);
    if (!ctx)
        return {};
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    CGContextDrawImage(ctx, CGRectMake(0, 0, px, px), cg);
    CGContextRelease(ctx);
    return image;
}

} // namespace

QIcon systemIconForExtension(const QString& ext)
{
    // objc runtime instead of an .mm, as in AppActivation.cpp
    using SendId = id (*)(id, SEL);
    using SendIdArg = id (*)(id, SEL, CFStringRef);
    using SendCgImage = CGImageRef (*)(id, SEL, CGRect*, id, id);

    const CFStringRef cfExt = ext.toCFString();
    QIcon icon;
    if (isRegistered(cfExt)) {
        // [[NSWorkspace sharedWorkspace] iconForFileType:ext]
        const id workspace = reinterpret_cast<SendId>(objc_msgSend)(
            reinterpret_cast<id>(objc_getClass("NSWorkspace")), sel_registerName("sharedWorkspace"));
        const id image = workspace ? reinterpret_cast<SendIdArg>(objc_msgSend)(
            workspace, sel_registerName("iconForFileType:"), cfExt) : nullptr;
        if (image) {
            for (const int px : {16, 32, 64}) {
                CGRect rect = CGRectMake(0, 0, px, px);
                // autoreleased: no release here
                const CGImageRef cg = reinterpret_cast<SendCgImage>(objc_msgSend)(
                    image, sel_registerName("CGImageForProposedRect:context:hints:"), &rect, nullptr, nullptr);
                if (cg)
                    icon.addPixmap(QPixmap::fromImage(imageOf(cg, px)));
            }
        }
    }
    CFRelease(cfExt);
    return icon;
}

#else

QIcon systemIconForExtension(const QString& ext)
{
    const QMimeType mime = QMimeDatabase().mimeTypeForFile(QStringLiteral("x.") + ext,
                                                           QMimeDatabase::MatchExtension);
    if (!mime.isValid() || mime.isDefault())
        return {};
    // by type: icon themes know no per-app file icons
    for (const QString& name : {mime.iconName(), mime.genericIconName()})
        if (QIcon::hasThemeIcon(name))
            return QIcon::fromTheme(name);
    return {};
}

#endif

} // namespace eMule
