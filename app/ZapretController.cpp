#include "app/ZapretController.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QUuid>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <utility>

namespace devour::app {
namespace {

constexpr qint64 ProfileBytesLimit = 64 * 1024;
constexpr qsizetype CommandCharactersLimit = 16384;
constexpr qsizetype CustomProfileLimit = 32;
constexpr qsizetype ProfileNameLimit = 80;
constexpr qsizetype CheckUrlLimit = 2048;
constexpr int CheckStartupDelayMilliseconds = 750;
constexpr int CheckSampleDelayMilliseconds = 500;
constexpr int CheckIntervalMilliseconds = 60000;
constexpr int CheckTimeoutMilliseconds = 5000;
constexpr int MinimumStableSamples = 2;
constexpr int ProcessPollMilliseconds = 250;
constexpr int SwitchConfirmationMilliseconds = 500;

[[nodiscard]] std::optional<QUrl> parseCheckUrl(const QString& input)
{
    const auto text = input.trimmed();
    if (text.isEmpty()) return QUrl{};
    if (text.size() > CheckUrlLimit) return std::nullopt;
    const QUrl url(text, QUrl::StrictMode);
    if (!url.isValid() || url.scheme() != "https" || url.host().isEmpty() ||
        url.authority().contains(u'@') || url.hasFragment()) {
        return std::nullopt;
    }
    return url;
}

[[nodiscard]] Qt::CaseSensitivity filesystemCase()
{
#ifdef _WIN32
    return Qt::CaseInsensitive;
#else
    return Qt::CaseSensitive;
#endif
}

[[nodiscard]] bool localPath(const QString& path, const bool directory)
{
    const QFileInfo info(path);
    if (!info.isAbsolute() || path.startsWith("//") || info.isSymLink() ||
        (directory ? !info.isDir() : !info.isFile()) ||
        info.canonicalFilePath().compare(path, filesystemCase()) != 0) {
        return false;
    }
#ifdef _WIN32
    const auto drive = QDir::toNativeSeparators(path.left(3)).toStdWString();
    const auto type = GetDriveTypeW(drive.c_str());
    if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE) return false;
    const auto native = QDir::toNativeSeparators(path).toStdWString();
    const auto attributes = GetFileAttributesW(native.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
#else
    return true;
#endif
}

[[nodiscard]] bool isProfileName(const QString& name)
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    static const QRegularExpression profileName(
        QStringLiteral(R"(\Ageneral(?: \([^\x00-\x1f<>:"/\\|?*]+\))?\.conf\z)"));
#else
    static const QRegularExpression profileName(
        QStringLiteral(R"(\Ageneral(?: \([^\x00-\x1f<>:"/\\|?*]+\))?\.bat\z)"),
        QRegularExpression::CaseInsensitiveOption);
#endif
    return profileName.match(name).hasMatch();
}

[[nodiscard]] QStringList listProfiles(const QString& directory)
{
    if (!localPath(directory, true)) return {};
    const auto names = QDir(directory).entryList(QDir::Files | QDir::NoSymLinks,
        QDir::Name | QDir::IgnoreCase);
    QStringList profiles;
    for (const auto& name : names) {
        if (isProfileName(name) && ZapretController::readLaunchProfile(directory, name))
            profiles.append(name);
    }
    return profiles;
}

// Only the argument list of the single winws launch line is data. All other
// batch commands, including helper calls and environment changes, stay inert.
#if !defined(Q_OS_LINUX) || defined(Q_OS_ANDROID)
[[nodiscard]] QString profileCommand(const QString& text)
{
    static const QRegularExpression startLine(QStringLiteral(R"(\A@?start\b)"),
        QRegularExpression::CaseInsensitiveOption);
    static const QRegularExpression launch(
        QStringLiteral(R"zapret(\A@?start\s+"[^"\r\n]*"\s+(?:/min\s+)?"%BIN%winws\.exe"\s+(.+)\z)zapret"),
        QRegularExpression::CaseInsensitiveOption);
    QString command;
    bool found = false;
    bool continued = false;
    for (auto line : text.trimmed().split(u'\n')) {
        line = line.trimmed();
        if (startLine.match(line).hasMatch()) {
            if (found) return {};
            const auto match = launch.match(line);
            if (!match.hasMatch()) return {};
            found = true;
            line = match.captured(1);
        } else if (!continued) {
            continue;
        }
        if (line.isEmpty()) return {};
        continued = line.endsWith(u'^');
        if (continued) line.chop(1);
        command += line.trimmed() + u' ';
    }
    // cmd also treats the last argv line with a trailing caret at EOF as a
    // completed command. Older Flowseal bundles include one such profile.
    return found && command.size() < CommandCharactersLimit ? command.trimmed() : QString{};
}
#endif

const QRegularExpression& profileArgumentPattern()
{
    static const QRegularExpression pattern(
        QStringLiteral(R"zapret(\s*--([a-z0-9-]+)(?:=(?:"([^"\r\n]+)"|([^\s"]+)))?(?=\s|\z))zapret"));
    return pattern;
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
bool validQueueNumber(QStringView value)
{
    bool ok = false;
    const auto queue = value.toUInt(&ok);
    return ok && queue <= 65535 && value == QString::number(queue);
}

QString rebindStoredQueue(QString arguments, quint16 requiredQueue)
{
    const auto text = QStringView(arguments).trimmed();
    const auto leadingSpace = text.data() - arguments.constData();
    qsizetype queueStart = -1;
    qsizetype queueLength = 0;
    for (qsizetype offset = 0; offset < text.size();) {
        const auto match = profileArgumentPattern().matchView(text, offset, QRegularExpression::NormalMatch,
            QRegularExpression::AnchorAtOffsetMatchOption);
        if (!match.hasMatch()) return arguments;
        offset = match.capturedEnd();
        if (match.capturedView(1) != u"qnum") continue;

        const int valueCapture = match.capturedView(2).isEmpty() ? 3 : 2;
        const auto value = match.capturedView(valueCapture);
        if (queueStart >= 0 || !validQueueNumber(value)) return arguments;
        queueStart = leadingSpace + match.capturedStart(valueCapture);
        queueLength = value.size();
    }
    // Queue assignment belongs to the new installation. Rewrite the old queue
    // in the loaded copy without altering profile settings or other options.
    if (queueStart >= 0) arguments.replace(queueStart, queueLength, QString::number(requiredQueue));
    return arguments;
}
#endif

[[nodiscard]] std::optional<QStringList> profileArguments(const QString& command, const QDir& root)
{
    if (command.size() >= CommandCharactersLimit || command.contains(QChar::Null)) return std::nullopt;
    const auto text = command.trimmed();
    static const QRegularExpression scalar(QStringLiteral(R"(\A[A-Za-z0-9_.,+:=\-]+\z)"));
    static const QRegularExpression resource(
        QStringLiteral(R"(\A%(BIN|LISTS)%([A-Za-z0-9_][A-Za-z0-9_. -]*\.(?:bin|txt))\z)"));
    static const QRegularExpression hexData(QStringLiteral(R"(\A0x(?:[A-Fa-f0-9]{2})+\z)"));
    static const QSet<QString> scalarOptions{
#if !defined(Q_OS_LINUX) || defined(Q_OS_ANDROID)
        "wf-tcp", "wf-udp",
#endif
        "filter-l3", "filter-l7", "filter-tcp", "filter-udp",
        "dpi-desync", "dpi-desync-autottl", "dpi-desync-fake-tls-mod", "dpi-desync-fooling",
        "dpi-desync-repeats", "dpi-desync-split-pos", "dpi-desync-split-seqovl", "dpi-desync-ttl",
    };
    static const QSet<QString> binaryOptions{
        "dpi-desync-fake-quic", "dpi-desync-fake-tls", "dpi-desync-split-seqovl-pattern",
    };
    static const QSet<QString> listOptions{"hostlist", "hostlist-exclude", "ipset", "ipset-exclude"};
    QStringList arguments;
    for (qsizetype offset = 0; offset < text.size();) {
        const auto match = profileArgumentPattern().match(text, offset, QRegularExpression::NormalMatch,
            QRegularExpression::AnchorAtOffsetMatchOption);
        if (!match.hasMatch()) return std::nullopt;
        offset = match.capturedEnd();
        const auto option = match.captured(1);
        auto value = match.captured(2).isEmpty() ? match.captured(3) : match.captured(2);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
        if (option == "qnum") {
            if (!validQueueNumber(value)) return std::nullopt;
        } else
#endif
        if (scalarOptions.contains(option)) {
            if (value.isEmpty() ? option != "dpi-desync-autottl" : !scalar.match(value).hasMatch())
                return std::nullopt;
        } else if (listOptions.contains(option) || binaryOptions.contains(option)) {
            const bool binary = binaryOptions.contains(option);
            if (!(binary && hexData.match(value).hasMatch())) {
                const auto file = resource.match(value);
                if (!file.hasMatch() || file.captured(1) != (binary ? "BIN" : "LISTS"))
                    return std::nullopt;
                const auto subdir = root.filePath(binary ? "bin" : "lists");
                value = QDir(subdir).filePath(file.captured(2));
                if (!localPath(subdir, true) || !localPath(value, false)) return std::nullopt;
            }
        } else if (option != "new" || !value.isEmpty()) {
            return std::nullopt;
        }
        arguments.append(value.isEmpty() ? "--" + option : "--" + option + u'=' + value);
    }
    return arguments.isEmpty() ? std::nullopt : std::optional{arguments};
}

[[nodiscard]] QString readProfileCommand(const QString& bundle, const QString& fileName)
{
    if (!isProfileName(fileName)) return {};
    const auto path = QDir(bundle).filePath(fileName);
    if (!localPath(path, false)) return {};
    QFile profile(path);
    if (!profile.open(QIODevice::ReadOnly) || profile.size() > ProfileBytesLimit) return {};
    const auto raw = profile.read(ProfileBytesLimit + 1);
    if (raw.size() > ProfileBytesLimit || raw.contains('\0')) return {};
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // A native profile is an argument list. A line beginning with # is a comment.
    QStringList options;
    for (const auto& line : QString::fromUtf8(raw).split(u'\n')) {
        const auto text = line.trimmed();
        if (!text.isEmpty() && !text.startsWith(u'#')) options.append(text);
    }
    return options.join(u' ');
#else
    return profileCommand(QString::fromUtf8(raw));
#endif
}

[[nodiscard]] QString bundleExecutable(const QString& directory)
{
    if (!localPath(directory, true)) return {};
    const QDir bundle(directory);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    for (const auto& relative : {"nfq/nfqws", "bin/nfqws"}) {
        const auto path = bundle.filePath(QLatin1StringView(relative));
        if (!localPath(path, false) || !QFileInfo(path).isExecutable()) continue;
        struct stat info{};
        if (::stat(QFile::encodeName(path).constData(), &info) == 0 && !(info.st_mode & (S_ISUID | S_ISGID)))
            return path;
    }
    return {};
#else
    const auto bin = bundle.filePath("bin");
    const auto path = QDir(bin).filePath("winws.exe");
    return localPath(bin, true) && localPath(path, false) ? path : QString{};
#endif
}

[[nodiscard]] std::optional<ZapretLaunchProfile> resolveArguments(const QString& directory,
    const QString& command, const std::optional<quint16> requiredQueue = std::nullopt)
{
    const QDir root(directory);
    const auto executable = bundleExecutable(directory);
    if (executable.isEmpty()) return std::nullopt;
    auto arguments = profileArguments(command, root);
    if (!arguments) return std::nullopt;
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    qsizetype queues = 0;
    for (const auto& argument : *arguments) {
        if (!argument.startsWith(QStringLiteral("--qnum="))) continue;
        ++queues;
        if (requiredQueue && argument != QStringLiteral("--qnum=%1").arg(*requiredQueue)) return std::nullopt;
    }
    if (queues != 1) return std::nullopt;
#else
    Q_UNUSED(requiredQueue)
#endif
    return ZapretLaunchProfile{executable, QFileInfo(executable).absolutePath(), std::move(*arguments), command};
}

[[nodiscard]] bool isCustomProfileId(const QString& id)
{
    static const QRegularExpression format(
        QStringLiteral(R"(\Acustom:[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}\z)"));
    return format.match(id).hasMatch();
}

[[nodiscard]] bool validCustomProfileName(const QString& name)
{
    static const QRegularExpression invalid(
        QStringLiteral(R"zapret([\p{Cc}\p{Cf}<>:"/\\|?*])zapret"));
    return !name.isEmpty() && name.size() <= ProfileNameLimit && !invalid.match(name).hasMatch();
}

#ifdef _WIN32
[[nodiscard]] bool anotherZapretRunning()
{
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    for (auto ok = Process32FirstW(snapshot, &entry); ok && !found; ok = Process32NextW(snapshot, &entry)) {
        const auto image = QString::fromWCharArray(entry.szExeFile);
        found = image.compare("winws.exe", Qt::CaseInsensitive) == 0 ||
            image.compare("winws2.exe", Qt::CaseInsensitive) == 0;
    }
    CloseHandle(snapshot);
    return found;
}

[[nodiscard]] HANDLE launchOwnedWindowsProcess(const ZapretLaunchProfile& profile, bool tuning)
{
    // The local controller harness exercises an inert process from an already
    // elevated test shell. Production panels always supply a broker callback.
    if (!IsUserAnAdmin()) return nullptr;
    QStringList quoted;
    for (const auto& argument : profile.arguments)
        quoted.append(u'"' + QDir::toNativeSeparators(argument) + u'"');
    const auto parameters = quoted.join(u' ').toStdWString();
    const auto image = QDir::toNativeSeparators(profile.executable).toStdWString();
    const auto workingDirectory = QDir::toNativeSeparators(profile.workingDirectory).toStdWString();
    const auto heldImage = CreateFileW(image.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (heldImage == INVALID_HANDLE_VALUE) return nullptr;
    const auto closeImage = qScopeGuard([heldImage] { CloseHandle(heldImage); });
    FILE_ATTRIBUTE_TAG_INFO imageAttributes{};
    if (!GetFileInformationByHandleEx(heldImage, FileAttributeTagInfo, &imageAttributes, sizeof(imageAttributes)) ||
        (imageAttributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) return nullptr;

    SHELLEXECUTEINFOW launch{};
    launch.cbSize = sizeof(launch);
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    if (tuning) launch.fMask |= SEE_MASK_FLAG_NO_UI;
    launch.lpVerb = L"open";
    launch.lpFile = image.c_str();
    launch.lpParameters = parameters.c_str();
    launch.lpDirectory = workingDirectory.c_str();
    launch.nShow = SW_HIDE;
    return ShellExecuteExW(&launch) ? launch.hProcess : nullptr;
}
#endif

} // namespace

ZapretController::ZapretController(QString settingsPath, QObject* parent, QNetworkAccessManager* checkNetwork,
    const std::optional<quint16> requiredQueue)
    : QObject(parent), settingsPath_(std::move(settingsPath)), requiredQueue_(requiredQueue), checkNetwork_(checkNetwork)
{
    connect(&processTimer_, &QTimer::timeout, this, &ZapretController::observeProcess);
    tuningTimer_.setSingleShot(true);
    connect(&tuningTimer_, &QTimer::timeout, this, &ZapretController::continueTuning);
    checkTimer_.setSingleShot(true);
    connect(&checkTimer_, &QTimer::timeout, this, &ZapretController::checkConnection);
    if (settingsPath_.isEmpty()) return;
    QSettings settings(settingsPath_, QSettings::IniFormat);
    checkUrl_ = parseCheckUrl(settings.value("checkUrl").toString()).value_or(QUrl{});
    if (!supported()) return;
    directory_ = settings.value("bundle").toString();
    selectedProfile_ = settings.value("profile").toString();
    settings.beginGroup("customProfiles");
    for (const auto& id : settings.childGroups()) {
        if (customProfiles_.size() == CustomProfileLimit) break;
        if (!isCustomProfileId(id)) continue;
        const auto name = settings.value(id + "/name").toString().trimmed();
        auto arguments = settings.value(id + "/arguments").toString();
        if (validCustomProfileName(name) && !arguments.trimmed().isEmpty() &&
            arguments.size() < CommandCharactersLimit && !arguments.contains(QChar::Null)) {
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
            if (requiredQueue_) arguments = rebindStoredQueue(std::move(arguments), *requiredQueue_);
#endif
            customProfiles_.insert(id, CustomProfile{name, std::move(arguments)});
        }
    }
    refresh();
}

ZapretController::~ZapretController()
{
    static_cast<void>(resetConnectionCheck());
#ifdef _WIN32
    if (process_) {
        if (WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) TerminateProcess(process_, ERROR_CANCELLED);
        CloseHandle(process_);
    }
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (process_) {
        process_->kill();
        process_->waitForFinished(2000);
    }
#endif
}

bool ZapretController::supported() const
{
#if defined(_WIN32) || (defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID))
    return true;
#else
    return false;
#endif
}

void ZapretController::setEnabled(bool enabled)
{
    if (enabled_ == enabled) return;
    enabled_ = enabled;
    if (!enabled_) {
        switching_.reset();
        tuningTimer_.stop();
        tuning_.reset();
        tuningResult_.clear();
        cancelStart_ = starting_;
        synchronizeConnectionCheck();
        stopProcess();
    }
    emit changed();
}

bool ZapretController::tuningRequiresAdmin() const
{
#ifdef _WIN32
    return windowsReady_ ? !windowsReady_() : !IsUserAnAdmin();
#else
    return false;
#endif
}

bool ZapretController::canTune() const
{
    return enabled_ && supported() && !busy() && !directory_.isEmpty() && !checkUrl_.isEmpty() &&
        (!builtinProfiles_.isEmpty() || !customProfiles_.isEmpty()) && !tuningRequiresAdmin();
}

int ZapretController::tuningIndex() const
{
    return tuning_ ? int(tuning_->index + 1) : 0;
}

int ZapretController::tuningTotal() const
{
    return tuning_ ? int(tuning_->candidates.size()) : 0;
}

QString ZapretController::tuningState() const
{
    return tuning_ ? QStringLiteral("testing") : tuningResult_;
}

std::optional<ZapretLaunchProfile> ZapretController::readLaunchProfile(
    const QString& bundleDirectory, const QString& fileName)
{
    const auto directory = QDir::cleanPath(QDir::fromNativeSeparators(bundleDirectory));
    return resolveArguments(directory, readProfileCommand(directory, fileName));
}

#ifdef Q_OS_WIN
std::optional<ZapretLaunchProfile> ZapretController::resolveEngineProfile(
    const QString& bundleDirectory, const QString& arguments)
{
    const auto directory = QDir::cleanPath(QDir::fromNativeSeparators(bundleDirectory));
    return resolveArguments(directory, arguments);
}

void ZapretController::setWindowsEngineCallbacks(
    std::function<void*(const QString&)> launch, std::function<bool()> ready)
{
    windowsLaunch_ = std::move(launch);
    windowsReady_ = std::move(ready);
}
#endif

QStringList ZapretController::profiles() const
{
    return builtinProfiles_ + customProfiles_.keys();
}

QVariantList ZapretController::profileOptions() const
{
    QVariantList options;
    for (const auto& id : builtinProfiles_)
        options.append(QVariantMap{{"id", id}, {"name", id}, {"custom", false}});
    for (auto item = customProfiles_.cbegin(); item != customProfiles_.cend(); ++item)
        options.append(QVariantMap{{"id", item.key()}, {"name", item->name}, {"custom", true}});
    return options;
}

QString ZapretController::profileArgumentsText(const QString& id) const
{
    const auto custom = customProfiles_.constFind(id);
    if (custom != customProfiles_.cend()) return custom->arguments;
    return readProfileCommand(directory_, id);
}

std::optional<ZapretLaunchProfile> ZapretController::resolveProfile(const QString& id) const
{
    return resolveArguments(directory_, profileArgumentsText(id), requiredQueue_);
}

bool ZapretController::applyPending() const
{
    if (!active_ || selectedProfile_.isEmpty()) return false;
    if (active_->id != selectedProfile_) return true;
    const auto selected = resolveProfile(selectedProfile_);
    return selected && selected->arguments != active_->launch.arguments;
}

void ZapretController::chooseDirectory(const QUrl& folder)
{
    if (!supported() || running() || busy()) return;
    const auto directory = QDir::cleanPath(QDir::fromNativeSeparators(folder.toLocalFile()));
    if (!folder.isLocalFile() || bundleExecutable(directory).isEmpty()) {
        updateError("directory");
        return;
    }
    auto builtins = listProfiles(directory);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    const auto general = builtins.indexOf("general.conf");
#else
    const auto general = builtins.indexOf("general.bat");
#endif
    const auto profile = customProfiles_.contains(selectedProfile_) ||
        (directory == directory_ && builtins.contains(selectedProfile_)) ? selectedProfile_ :
        builtins.value(general >= 0 ? general : 0);
    if (!saveSelection(directory, profile)) { updateError("storage"); return; }
    directory_ = directory;
    builtinProfiles_ = std::move(builtins);
    selectedProfile_ = profile;
    tuningResult_.clear();
    updateError();
}

void ZapretController::refresh()
{
    if (!supported() || running() || busy()) return;
    builtinProfiles_ = listProfiles(directory_);
    if (!profiles().contains(selectedProfile_)) selectedProfile_.clear();
    updateError();
}

void ZapretController::selectProfile(const QString& id)
{
    if (!supported() || busy()) return;
    if (!profiles().contains(id)) { updateError("profile"); return; }
    if (!saveSelection(directory_, id)) { updateError("storage"); return; }
    if (selectedProfile_ != id) tuningResult_.clear();
    selectedProfile_ = id;
    updateError();
}

bool ZapretController::saveCustomProfile(const QString& id, const QString& name, const QString& argumentsText)
{
    if (!supported() || busy()) return false;
    if (!id.isEmpty() && !customProfiles_.contains(id)) { updateError("profile"); return false; }
    if (id.isEmpty() && customProfiles_.size() >= CustomProfileLimit) { updateError("profile_limit"); return false; }
    const auto label = name.trimmed();
    if (!validCustomProfileName(label) || builtinProfiles_.contains(label, Qt::CaseInsensitive)) {
        updateError("profile_name");
        return false;
    }
    for (auto item = customProfiles_.cbegin(); item != customProfiles_.cend(); ++item) {
        if (item.key() != id && item->name.compare(label, Qt::CaseInsensitive) == 0) {
            updateError("profile_name");
            return false;
        }
    }
    const auto arguments = argumentsText.trimmed();
    if (!resolveArguments(directory_, arguments, requiredQueue_)) { updateError("configuration"); return false; }
    if (settingsPath_.isEmpty()) { updateError("storage"); return false; }
    const auto profileId = id.isEmpty() ? "custom:" + QUuid::createUuid().toString(QUuid::WithoutBraces) : id;
    const auto key = "customProfiles/" + profileId;
    QSettings settings(settingsPath_, QSettings::IniFormat);
    settings.setValue(key + "/name", label);
    settings.setValue(key + "/arguments", arguments);
    settings.setValue("profile", profileId);
    settings.sync();
    if (settings.status() != QSettings::NoError) { updateError("storage"); return false; }
    customProfiles_.insert(profileId, CustomProfile{label, arguments});
    selectedProfile_ = profileId;
    tuningResult_.clear();
    updateError();
    return true;
}

void ZapretController::start()
{
    if (!supported()) { if (enabled_) updateError("unsupported"); return; }
    if (!enabled_ || running() || busy()) return;
    if (directory_.isEmpty()) { updateError("directory"); return; }
    if (selectedProfile_.isEmpty()) { updateError("profile"); return; }
    auto profile = resolveProfile(selectedProfile_);
    if (!profile) { updateError("configuration"); return; }
    tuningResult_.clear();
    startProcess(RunningProfile{selectedProfile_, std::move(*profile)});
}

void ZapretController::applyProfile()
{
    if (!enabled_ || !active_ || busy() || selectedProfile_.isEmpty()) return;
    auto profile = resolveProfile(selectedProfile_);
    if (!profile) { updateError("configuration"); return; }
    if (active_->id == selectedProfile_ && profile->arguments == active_->launch.arguments) return;
    tuningResult_.clear();
    switching_ = ProfileSwitch{RunningProfile{selectedProfile_, std::move(*profile)}, *active_};
    stopProcess();
}

void ZapretController::tuneProfiles()
{
    if (!canTune()) return;

    ProfileTuning session;
    session.previous = active_;
    const auto preferred = active_ ? active_->id : selectedProfile_;
    auto ids = profiles();
    const auto preferredIndex = ids.indexOf(preferred);
    if (preferredIndex > 0) ids.move(preferredIndex, 0);
    for (const auto& id : std::as_const(ids)) {
        if (auto profile = resolveProfile(id))
            session.candidates.append(RunningProfile{id, std::move(*profile)});
    }
    if (session.candidates.isEmpty()) {
        tuningResult_ = QStringLiteral("failed");
        updateError("configuration");
        return;
    }

    switchLaunchTimer_.invalidate();
    tuning_ = std::move(session);
    tuningTimer_.start(0);
    if (resetConnectionCheck()) emit checkChanged();
    updateError();
}

void ZapretController::cancelTuning()
{
    if (!tuning_ || tuning_->result == QStringLiteral("cancelled")) return;
    tuning_->result = QStringLiteral("cancelled");
    tuningTimer_.start(0);
    if (resetConnectionCheck()) emit checkChanged();
}

void ZapretController::continueTuning()
{
    if (!tuning_ || starting_ || stopping_) return;
    const bool testing = tuning_->result.isEmpty();
    const auto* target = testing ? &tuning_->candidates.at(tuning_->index)
        : tuning_->result == QStringLiteral("selected") ? &tuning_->candidates.at(tuning_->bestIndex)
        : tuning_->previous ? &*tuning_->previous : nullptr;

    if (running()) {
        if (target && active_->id == target->id && active_->launch.arguments == target->launch.arguments) {
            if (!processAlive()) {
                observeProcess();
                return;
            }
            if (testing) updateError();
            else if (!switchLaunchTimer_.isValid()) finishTuning();
        } else {
            stopProcess();
        }
    } else if (target) {
        startProcess(*target);
    } else {
        finishTuning();
    }
}

void ZapretController::advanceTuning(int successes)
{
    if (successes >= MinimumStableSamples && successes > tuning_->bestSuccesses) {
        tuning_->bestSuccesses = successes;
        tuning_->bestIndex = tuning_->index;
    }
    if (tuning_->index + 1 < tuning_->candidates.size()) {
        ++tuning_->index;
    } else {
        tuning_->result = tuning_->bestIndex >= 0 ? QStringLiteral("selected") : QStringLiteral("no_winner");
    }
    tuningTimer_.start(0);
    if (resetConnectionCheck()) emit checkChanged();
    emit changed();
}

void ZapretController::finishTuning(const QString& error)
{
    if (error.isEmpty() && tuning_->result == QStringLiteral("selected")) {
        if (!saveSelection(directory_, active_->id)) {
            tuning_->result = QStringLiteral("failed");
            switchLaunchTimer_.invalidate();
            tuningTimer_.start(0);
            return;
        }
        selectedProfile_ = active_->id;
        tuningBestSuccesses_ = tuning_->bestSuccesses;
    }
    tuningResult_ = error.isEmpty() ? tuning_->result : QStringLiteral("failed");
    tuningTimer_.stop();
    tuning_.reset();
    switchLaunchTimer_.invalidate();
    updateError(error);
}

void ZapretController::startProcess(RunningProfile profile)
{
#ifdef _WIN32
    if (anotherZapretRunning()) { handleLaunchFailure("already_running"); return; }
    cancelStart_ = false;
    starting_ = true;
    updateError();
    if (cancelStart_ || !enabled_) {
        starting_ = false;
        updateError();
        return;
    }
    process_ = windowsLaunch_ ? windowsLaunch_(profile.launch.sourceArguments)
                             : launchOwnedWindowsProcess(profile.launch, tuning_.has_value());
    starting_ = false;
    if (cancelStart_ || !enabled_) {
        if (process_) {
            TerminateProcess(process_, ERROR_CANCELLED);
            CloseHandle(process_);
            process_ = nullptr;
        }
        updateError();
        return;
    }
    if (!process_) {
        handleLaunchFailure("launch");
        return;
    }
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (::geteuid() == 0) { handleLaunchFailure("privileged_manager"); return; }
    starting_ = true;
    cancelStart_ = false;
    updateError();
    if (cancelStart_ || !enabled_) {
        starting_ = false;
        updateError();
        return;
    }
    auto* child = new QProcess(this);
    child->setWorkingDirectory(profile.launch.workingDirectory);
    child->setStandardOutputFile(QProcess::nullDevice());
    child->setStandardErrorFile(QProcess::nullDevice());
    child->start(profile.launch.executable, profile.launch.arguments);
    const bool launched = child->waitForStarted(2000);
    starting_ = false;
    if (!launched) {
        delete child;
        if (cancelStart_ || !enabled_) updateError();
        else handleLaunchFailure("launch");
        return;
    }
    process_ = child;
#else
    Q_UNUSED(profile);
    return;
#endif
    processStarted(std::move(profile));
}

void ZapretController::processStarted(RunningProfile profile)
{
    active_ = std::move(profile);
    if (switching_ || (tuning_ && !tuning_->result.isEmpty())) switchLaunchTimer_.start();
    processTimer_.start(ProcessPollMilliseconds);
    if (cancelStart_ || !enabled_) stopProcess();
    else {
        if (tuning_ && tuning_->result == QStringLiteral("cancelled") &&
            (!tuning_->previous || tuning_->previous->id != active_->id ||
             tuning_->previous->launch.arguments != active_->launch.arguments)) {
            tuningTimer_.start(0);
        }
        updateError();
    }
}

void ZapretController::handleLaunchFailure(const QString& error)
{
    if (tuning_) {
        if (error != QStringLiteral("launch")) {
            finishTuning(error);
        } else if (tuning_->result.isEmpty()) {
            advanceTuning();
        } else if (tuning_->result == QStringLiteral("selected")) {
            tuning_->result = QStringLiteral("failed");
            tuningTimer_.start(0);
        } else {
            finishTuning(error);
        }
        return;
    }
    // A cancelled elevation or a separately running process should not cause another prompt.
    if (switching_ && !switching_->restoring && enabled_ && error == "launch") {
        switching_->restoring = true;
        startProcess(switching_->previous);
        return;
    }
    const auto failure = switching_ && error == "launch" ? QStringLiteral("switch_failed") : error;
    switching_.reset();
    updateError(failure);
}

void ZapretController::stop()
{
    if (busy() || !running()) return;
    tuningResult_.clear();
    stopProcess();
}

void ZapretController::stopProcess()
{
    if (!process_ || stopping_) return;
#ifdef _WIN32
    if (WaitForSingleObject(process_, 0) != WAIT_OBJECT_0 && !TerminateProcess(process_, ERROR_CANCELLED) &&
        WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
        if (tuning_) { finishTuning("stop"); return; }
        switching_.reset();
        updateError("stop");
        return;
    }
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    process_->kill();
#endif
    stopping_ = true;
    updateError();
    if (process_) observeProcess();
}

bool ZapretController::processAlive() const
{
#ifdef _WIN32
    return process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT;
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    return process_ && process_->state() != QProcess::NotRunning;
#else
    return false;
#endif
}

bool ZapretController::saveSelection(const QString& directory, const QString& profile)
{
    if (settingsPath_.isEmpty()) return false;
    QSettings settings(settingsPath_, QSettings::IniFormat);
    settings.setValue("bundle", directory);
    settings.setValue("profile", profile);
    settings.sync();
    return settings.status() == QSettings::NoError;
}

bool ZapretController::setCheckUrl(const QString& input)
{
    if (tuning_) return false;
    const auto url = parseCheckUrl(input);
    if (!url) { updateError("check_url"); return false; }
    if (*url == checkUrl_) {
        if (error_ == "check_url") updateError();
        return true;
    }
    if (settingsPath_.isEmpty()) { updateError("storage"); return false; }
    QSettings settings(settingsPath_, QSettings::IniFormat);
    settings.setValue("checkUrl", url->toString(QUrl::FullyEncoded));
    settings.sync();
    if (settings.status() != QSettings::NoError) { updateError("storage"); return false; }

    static_cast<void>(resetConnectionCheck());
    checkUrl_ = *url;
    tuningResult_.clear();
    updateError(error_ == "check_url" || error_ == "storage" ? QString{} : error_);
    emit checkChanged();
    return true;
}

bool ZapretController::shouldCheckConnection() const
{
    return enabled_ && running() && !starting_ && !stopping_ && !switching_ &&
        (!tuning_ || (tuning_->result.isEmpty() && !tuningTimer_.isActive())) && !checkUrl_.isEmpty();
}

bool ZapretController::resetConnectionCheck()
{
    checkTimer_.stop();
    if (auto* reply = std::exchange(checkReply_, nullptr)) {
        disconnect(reply, nullptr, this, nullptr);
        reply->abort();
        reply->deleteLater();
    }
    const bool statusChanged = checkState_ != "idle" || checkStatusCode_ != 0;
    checkState_ = QStringLiteral("idle");
    checkStatusCode_ = 0;
    checkSamples_ = 0;
    checkSuccesses_ = 0;
    return statusChanged;
}

void ZapretController::synchronizeConnectionCheck()
{
    if (!shouldCheckConnection()) {
        if (resetConnectionCheck()) emit checkChanged();
        return;
    }
    if (!checkReply_ && !checkTimer_.isActive()) checkTimer_.start(CheckStartupDelayMilliseconds);
}

void ZapretController::checkConnection()
{
    if (!shouldCheckConnection() || checkReply_) return;
    // The timer may run just before the process monitor observes an exit.
    if (!processAlive()) {
        observeProcess();
        return;
    }
    if (!checkNetwork_) checkNetwork_ = new QNetworkAccessManager(this);
    // Measure a fresh connection for each request, including when the profile changes.
    checkNetwork_->clearConnectionCache();
    QNetworkRequest request(checkUrl_);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setAttribute(QNetworkRequest::CacheSaveControlAttribute, false);
    auto* reply = checkNetwork_->head(request);
    checkReply_ = reply;
    connect(reply, &QNetworkReply::finished, this, [this, reply] { connectionCheckFinished(reply); });
    // This deadline also bounds a response that keeps sending small packets.
    QTimer::singleShot(CheckTimeoutMilliseconds, reply, [reply] {
        if (!reply->isFinished()) reply->abort();
    });
    if (checkState_ != QStringLiteral("checking")) {
        checkState_ = QStringLiteral("checking");
        checkStatusCode_ = 0;
        checkSamples_ = 0;
        checkSuccesses_ = 0;
    }
    emit checkChanged();
}

void ZapretController::connectionCheckFinished(QNetworkReply* reply)
{
    if (reply != checkReply_) return;
    checkReply_ = nullptr;
    reply->deleteLater();
    if (!shouldCheckConnection()) {
        if (resetConnectionCheck()) emit checkChanged();
        return;
    }
    if (!processAlive()) {
        observeProcess();
        return;
    }

    const auto error = reply->error();
    const auto status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const bool receivedResponse = error == QNetworkReply::NoError ||
        (error >= QNetworkReply::ContentAccessDenied && error <= QNetworkReply::UnknownContentError) ||
        (error >= QNetworkReply::InternalServerError && error <= QNetworkReply::UnknownServerError);
    if (error == QNetworkReply::NoError && status >= 200 && status < 300) {
        ++checkSuccesses_;
        if (checkStatusCode_ < 300) checkStatusCode_ = status;
    } else if (receivedResponse && status >= 300 && status < 600) {
        checkStatusCode_ = status;
    }
    ++checkSamples_;
    if (checkSamples_ < checkSampleTarget()) {
        checkTimer_.start(CheckSampleDelayMilliseconds);
        emit checkChanged();
        return;
    }
    checkState_ = checkSuccesses_ == checkSampleTarget() ? QStringLiteral("reachable")
        : checkSuccesses_ > 0 ? QStringLiteral("intermittent")
        : checkStatusCode_ > 0 ? QStringLiteral("http_error") : QStringLiteral("unreachable");
    if (tuning_) {
        advanceTuning(checkSuccesses_);
        return;
    }
    checkTimer_.start(CheckIntervalMilliseconds);
    emit checkChanged();
}

void ZapretController::updateError(QString error)
{
    error_ = std::move(error);
    synchronizeConnectionCheck();
    emit changed();
}

void ZapretController::observeProcess()
{
    if (!process_) return;
#ifdef _WIN32
    const auto status = WaitForSingleObject(process_, 0);
    if (status != WAIT_OBJECT_0) {
        if (status != WAIT_TIMEOUT) return;
#else
    if (processAlive()) {
#endif
        if (tuning_ && !tuning_->result.isEmpty() && !stopping_ &&
            switchLaunchTimer_.isValid() && switchLaunchTimer_.hasExpired(SwitchConfirmationMilliseconds)) {
            switchLaunchTimer_.invalidate();
            continueTuning();
        } else if (switching_ && !stopping_ &&
            switchLaunchTimer_.hasExpired(SwitchConfirmationMilliseconds)) {
            const auto outcome = switching_->restoring ? QStringLiteral("switch_restored") : QString{};
            switching_.reset();
            updateError(outcome);
        }
        return;
    }
#ifdef _WIN32
    CloseHandle(process_);
#elif defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    process_->deleteLater();
#endif
    process_ = nullptr;
    active_.reset();
    processTimer_.stop();
    switchLaunchTimer_.invalidate();
    const bool requested = std::exchange(stopping_, false);
    if (tuning_ && tuningTimer_.isActive()) return;
    if (requested) {
        if (tuning_) continueTuning();
        else if (switching_ && enabled_) startProcess(switching_->target);
        else updateError();
    } else {
        tuningResult_.clear();
        handleLaunchFailure("launch");
    }
}

} // namespace devour::app
