#include "app/WindowsRuntime.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QScopeGuard>

#include <array>
#include <iterator>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>

namespace devour::app {
namespace {

struct RuntimeFile {
    const char* relativePath;
    const char* sha256;
};

#ifdef ZAPRET_WINDOWS_RUNTIME_EMBEDDED
#include "ZapretWindowsRuntimePayload.h"
#else
constexpr std::array<RuntimeFile, 0> WindowsRuntimeFiles{};
#endif

constexpr qint64 FileLimit = 64 * 1024 * 1024;

std::wstring nativePath(const QString& path)
{
    return QDir::toNativeSeparators(path).toStdWString();
}

bool ordinaryPath(const QString& path, bool directory)
{
    const QFileInfo info(path);
    if (!info.isAbsolute() || info.isSymLink() ||
        info.canonicalFilePath().compare(info.absoluteFilePath(), Qt::CaseInsensitive) != 0) return false;
    const auto attributes = GetFileAttributesW(nativePath(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 &&
        bool(attributes & FILE_ATTRIBUTE_DIRECTORY) == directory;
}

QString systemProductRoot()
{
    PWSTR folder = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DEFAULT_PATH, nullptr, &folder))) return {};
    const auto freeFolder = qScopeGuard([&] { CoTaskMemFree(folder); });
    const auto programFiles = QDir::fromNativeSeparators(QString::fromWCharArray(folder));
    if (!ordinaryPath(programFiles, true)) return {};
    return QDir(programFiles).filePath("DevourZapret");
}

PSECURITY_DESCRIPTOR runtimeAcl(bool directory)
{
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    // Both directory and file objects are owned by Administrators. Standard
    // users can run the packaged engine and read profiles after setup.
    const auto* access = directory ? L"O:BAD:P(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;GRGX;;;BU)"
                                   : L"O:BAD:P(A;;FA;;;BA)(A;;FA;;;SY)(A;;GRGX;;;BU)";
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(access, SDDL_REVISION_1, &descriptor, nullptr))
        return nullptr;
    return descriptor;
}

ACCESS_MASK mappedMask(ACCESS_MASK mask)
{
    GENERIC_MAPPING mapping{FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    MapGenericMask(&mask, &mapping);
    return mask;
}

bool sameAccess(PACL actual, PACL expected)
{
    if (!actual || !expected || actual->AceCount != expected->AceCount) return false;
    for (DWORD index = 0; index < expected->AceCount; ++index) {
        void* left = nullptr;
        void* right = nullptr;
        if (!GetAce(actual, index, &left) || !GetAce(expected, index, &right)) return false;
        const auto* have = static_cast<const ACCESS_ALLOWED_ACE*>(left);
        const auto* want = static_cast<const ACCESS_ALLOWED_ACE*>(right);
        if (have->Header.AceType != ACCESS_ALLOWED_ACE_TYPE || have->Header.AceFlags != want->Header.AceFlags ||
            mappedMask(have->Mask) != mappedMask(want->Mask) ||
            !EqualSid(const_cast<DWORD*>(&have->SidStart), const_cast<DWORD*>(&want->SidStart))) return false;
    }
    return true;
}

bool protectedPath(const QString& path, bool directory, PSECURITY_DESCRIPTOR expected)
{
    if (!ordinaryPath(path, directory) || !expected) return false;
    PSECURITY_DESCRIPTOR actual = nullptr;
    PSID actualOwner = nullptr;
    PACL actualAcl = nullptr;
    auto encoded = nativePath(path);
    if (GetNamedSecurityInfoW(encoded.data(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
        &actualOwner, nullptr, &actualAcl, nullptr, &actual) != ERROR_SUCCESS) return false;
    const auto freeActual = qScopeGuard([&] { LocalFree(actual); });
    PSID expectedOwner = nullptr;
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL expectedAcl = nullptr;
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    return GetSecurityDescriptorOwner(expected, &expectedOwner, &defaulted) && expectedOwner && actualOwner &&
        EqualSid(actualOwner, expectedOwner) && GetSecurityDescriptorControl(actual, &control, &revision) &&
        (control & SE_DACL_PROTECTED) && GetSecurityDescriptorDacl(expected, &present, &expectedAcl, &defaulted) &&
        present && sameAccess(actualAcl, expectedAcl);
}

bool createProtectedDirectory(const QString& directory, PSECURITY_DESCRIPTOR descriptor)
{
    SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    if (!CreateDirectoryW(nativePath(directory).c_str(), &security) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    return protectedPath(directory, true, descriptor);
}

bool sealRuntimeFile(const QString& path, PSECURITY_DESCRIPTOR expected)
{
    if (!ordinaryPath(path, false)) return false;
    PSID owner = nullptr;
    PACL acl = nullptr;
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    if (!GetSecurityDescriptorOwner(expected, &owner, &defaulted) || !owner ||
        !GetSecurityDescriptorDacl(expected, &present, &acl, &defaulted) || !present || !acl) return false;
    auto encoded = nativePath(path);
    return SetNamedSecurityInfoW(encoded.data(), SE_FILE_OBJECT,
        OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
        owner, nullptr, acl, nullptr) == ERROR_SUCCESS && protectedPath(path, false, expected);
}

bool matchesRuntimeFile(const QString& path, const RuntimeFile& asset)
{
    if (!ordinaryPath(path, false)) return false;
    QFile file(path);
    QCryptographicHash digest(QCryptographicHash::Sha256);
    return file.open(QIODevice::ReadOnly) && file.size() <= FileLimit && digest.addData(&file) &&
        digest.result().toHex() == asset.sha256;
}

bool writeRuntimeFile(const QString& target, const RuntimeFile& asset)
{
    const auto targetInfo = QFileInfo(target);
    if (targetInfo.isSymLink() || (targetInfo.exists() && !ordinaryPath(target, false))) return false;
    QFile embedded(QStringLiteral(":/zapret/runtime/") + QLatin1StringView(asset.relativePath));
    if (!embedded.open(QIODevice::ReadOnly) || embedded.size() > FileLimit) return false;
    const auto bytes = embedded.readAll();
    if (bytes.size() != embedded.size() || QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex() != asset.sha256)
        return false;
    QSaveFile file(target);
    return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit() &&
        matchesRuntimeFile(target, asset);
}

template<typename EnsureDirectory>
bool ensureRuntimeDirectories(const QString& bundle, EnsureDirectory ensure)
{
    return ensure(bundle) && ensure(QDir(bundle).filePath("bin")) && ensure(QDir(bundle).filePath("licenses"));
}

QString versionedDirectory(const QString& root)
{
    return QDir(root).filePath(QStringLiteral("runtime-v%1").arg(ZAPRET_MOD_VERSION));
}

} // namespace

QString prepareWindowsUserBundle(const QString& dataDirectory)
{
    if (std::empty(WindowsRuntimeFiles) || !ordinaryPath(dataDirectory, true)) return {};
    const auto bundle = versionedDirectory(dataDirectory);
    if (!ensureRuntimeDirectories(bundle, [](const QString& path) {
        return QDir().mkpath(path) && ordinaryPath(path, true);
    })) return {};
    for (const auto& asset : WindowsRuntimeFiles) {
        const auto target = QDir(bundle).filePath(QLatin1StringView(asset.relativePath));
        if (!matchesRuntimeFile(target, asset) && !writeRuntimeFile(target, asset)) return {};
    }
    return bundle;
}

QString verifiedWindowsSystemBundle()
{
    if (std::empty(WindowsRuntimeFiles)) return {};
    const auto root = systemProductRoot();
    if (root.isEmpty()) return {};
    auto* acl = runtimeAcl(true);
    auto* fileAcl = runtimeAcl(false);
    const auto freeAcls = qScopeGuard([&] { LocalFree(acl); LocalFree(fileAcl); });
    if (!acl || !fileAcl) return {};
    const auto bundle = versionedDirectory(root);
    if (!protectedPath(root, true, acl) || !ensureRuntimeDirectories(bundle, [acl](const QString& path) {
        return protectedPath(path, true, acl);
    })) return {};
    for (const auto& asset : WindowsRuntimeFiles) {
        const auto target = QDir(bundle).filePath(QLatin1StringView(asset.relativePath));
        if (!protectedPath(target, false, fileAcl) || !matchesRuntimeFile(target, asset)) return {};
    }
    return bundle;
}

bool installWindowsSystemBundle()
{
    if (std::empty(WindowsRuntimeFiles) || !IsUserAnAdmin()) return false;
    const auto root = systemProductRoot();
    if (root.isEmpty()) return false;
    auto* acl = runtimeAcl(true);
    auto* fileAcl = runtimeAcl(false);
    const auto freeAcls = qScopeGuard([&] { LocalFree(acl); LocalFree(fileAcl); });
    if (!acl || !fileAcl) return false;
    const auto bundle = versionedDirectory(root);
    if (!createProtectedDirectory(root, acl) || !ensureRuntimeDirectories(bundle, [acl](const QString& path) {
        return createProtectedDirectory(path, acl);
    })) return false;
    for (const auto& asset : WindowsRuntimeFiles) {
        const auto target = QDir(bundle).filePath(QLatin1StringView(asset.relativePath));
        if (!matchesRuntimeFile(target, asset) && !writeRuntimeFile(target, asset)) return false;
        if (!sealRuntimeFile(target, fileAcl)) return false;
    }
    return !verifiedWindowsSystemBundle().isEmpty();
}

} // namespace devour::app
