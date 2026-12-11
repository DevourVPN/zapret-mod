#include "app/PanelChannel.h"
#include "app/ZapretPanel.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QSaveFile>
#include <QStandardPaths>

#include <cstdio>

#ifdef Q_OS_WIN
#include "app/WindowsEngineSession.h"

#include <windows.h>
#include <shlobj.h>
#else
#include <unistd.h>
#endif

namespace {

bool ordinaryUser()
{
#ifdef Q_OS_WIN
    return !IsUserAnAdmin();
#else
    return ::geteuid() != 0 && ::geteuid() == ::getuid();
#endif
}

#ifdef Q_OS_WIN
bool migrateSettings(const QString& target)
{
    if (QFile::exists(target)) return true;
    const auto localData = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (localData.isEmpty()) return true;
    QFile legacy(QFileInfo(target).dir().filePath("settings.ini"));
    if (!legacy.exists()) legacy.setFileName(QDir(localData).filePath("Devour/Devour/zapret.ini"));
    if (!legacy.exists()) return true;

    constexpr qint64 maxSettingsSize = 4 * 1024 * 1024;
    if (!legacy.open(QIODevice::ReadOnly) || legacy.size() > maxSettingsSize) return false;
    const auto bytes = legacy.read(maxSettingsSize + 1);
    if (legacy.error() != QFileDevice::NoError || bytes.size() > maxSettingsSize) return false;
    QSaveFile replacement(target);
    return replacement.open(QIODevice::WriteOnly) && replacement.write(bytes) == bytes.size() &&
        replacement.commit();
}
#endif

int startupFailure(const char* message)
{
    std::fputs(message, stderr);
    std::fputc('\n', stderr);
    return 1;
}

} // namespace

int main(int argc, char** argv)
{
#ifdef Q_OS_WIN
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32))
        return startupFailure("Could not limit the Windows library search path.");
#endif
    QCoreApplication application(argc, argv);
    application.setApplicationName("ZapretMod");
    application.setApplicationVersion(ZAPRET_MOD_VERSION);
    application.setOrganizationName("DevourVPN");
    const auto arguments = application.arguments();
#ifdef Q_OS_WIN
    if (arguments.size() > 1 && arguments.at(1) == "--zapret-windows-engine-broker")
        return devour::app::runWindowsEngineBroker(arguments);
#endif
    if (arguments.size() != 2 || arguments.at(1) != "--devour-panel-v1")
        return startupFailure("Open Zapret from the Mods page in Devour.");
    if (!ordinaryUser()) return startupFailure("Open Devour as a standard user.");

    auto dataDirectory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
#ifdef Q_OS_WIN
    const auto stateDirectory = qEnvironmentVariable("DEVOUR_ZAPRET_STATE_HOME");
    if (!stateDirectory.isEmpty() && QDir::isAbsolutePath(stateDirectory))
        dataDirectory = QDir::cleanPath(stateDirectory);
#endif
    if (dataDirectory.isEmpty() || !QDir().mkpath(dataDirectory))
        return startupFailure("The local settings folder is unavailable.");
    QLockFile lock(QDir(dataDirectory).filePath("instance.lock"));
    if (!lock.tryLock()) return startupFailure("Zapret is already open for this user.");
#ifdef Q_OS_WIN
    const auto settings = QDir(dataDirectory).filePath("panel-settings.ini");
    if (stateDirectory.isEmpty() && !migrateSettings(settings))
        std::fputs("Previous Zapret settings could not be imported.\n", stderr);
#else
    const auto settings = QDir(dataDirectory).filePath("settings.ini");
#endif

    devour::app::PanelChannel channel;
    QObject::connect(&channel, &devour::app::PanelChannel::disconnected, &application, &QCoreApplication::quit);
    devour::app::ZapretPanel panel(channel, settings);
    if (!panel.start()) return startupFailure("Could not write the Zapret panel descriptor.");
    return application.exec();
}
