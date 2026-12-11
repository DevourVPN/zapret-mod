#include "app/ZapretPanel.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QScopeGuard>
#include <QUrl>

#include <limits>

#ifdef Q_OS_WIN
#include "app/WindowsRuntime.h"
#endif

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
#include <unistd.h>
#endif

namespace devour::app {
namespace {

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
constexpr bool LinuxSetup = true;

bool protectedPath(const QFileInfo& info)
{
    return info.ownerId() == 0 && !info.isSymLink() && info.canonicalFilePath() == info.absoluteFilePath() &&
        !(info.permissions() & (QFileDevice::WriteGroup | QFileDevice::WriteOther));
}
#else
constexpr bool LinuxSetup = false;
#endif

std::optional<quint16> expectedQueue()
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    const auto uid = ::geteuid();
    if (uid > 0 && uid <= std::numeric_limits<quint16>::max()) return static_cast<quint16>(uid);
#endif
    return std::nullopt;
}

QString packagedBundle()
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    const auto queue = expectedQueue();
    if (!queue) return {};
    const auto markerPath = QStringLiteral("/run/devour-zapret/%1.ready").arg(*queue);
    const QFileInfo markerInfo(markerPath);
    if (!markerInfo.isFile() || !protectedPath(markerInfo)) return {};
    QFile marker(markerPath);
    QFile bootId(QStringLiteral("/proc/sys/kernel/random/boot_id"));
    if (!marker.open(QIODevice::ReadOnly) || !bootId.open(QIODevice::ReadOnly) || marker.size() > 64) return {};
    const auto boot = bootId.read(64).trimmed();
    if (boot.isEmpty() || marker.read(64).trimmed() != boot) return {};

    const auto bundle = QStringLiteral("/var/lib/devour-zapret/%1/v%2").arg(*queue).arg(ZAPRET_MOD_VERSION);
    const QFileInfo directory(bundle);
    const QFileInfo engine(QDir(bundle).filePath(QStringLiteral("nfq/nfqws")));
    if (!directory.isDir() || !protectedPath(directory) || !engine.isFile() || !engine.isExecutable() ||
        !protectedPath(engine)) return {};
    return bundle;
#elif defined(Q_OS_WIN)
    return verifiedWindowsSystemBundle();
#else
    return {};
#endif
}

QJsonObject row(const char* id, const char* kind, const QString& label)
{
    return {{"id", QLatin1StringView(id)}, {"kind", QLatin1StringView(kind)}, {"label", label}};
}

QJsonObject value(const QString& text, bool enabled = true, bool visible = true)
{
    return {{"value", text}, {"enabled", enabled}, {"visible", visible}};
}

QJsonObject action(bool enabled, bool visible = true)
{
    return {{"enabled", enabled}, {"visible", visible}};
}

} // namespace

ZapretPanel::ZapretPanel(PanelChannel& channel, const QString& settingsPath)
    : channel_(channel), controller_(settingsPath, nullptr, nullptr, expectedQueue()),
      dataDirectory_(QFileInfo(settingsPath).absolutePath())
{
#ifdef Q_OS_WIN
    controller_.setWindowsEngineCallbacks(
        [this](const QString& rawArgs) { return windowsEngine_.startEngine(rawArgs); },
        [this] { return windowsEngine_.ready(); });
#endif
    reloadBundle();
    connect(&controller_, &ZapretController::changed, this, &ZapretPanel::publish);
    connect(&controller_, &ZapretController::checkChanged, this, &ZapretPanel::publish);
    connect(&channel_, &PanelChannel::eventReceived, this, &ZapretPanel::handleEvent);
#ifdef Q_OS_WIN
    connect(&windowsEngine_, &WindowsEngineSession::changed, this, [this] {
        if (networkReady_ != windowsEngine_.ready()) reloadBundle();
        const auto error = windowsEngine_.error();
        setupError_ = error == "elevation_cancelled" ? tr("System authorization was cancelled.")
            : error == "launch" ? tr("Windows could not start the protected packet processor.")
            : error == "already_running" ? tr("Another instance of the packet processor is running.")
            : error.isEmpty() ? QString{} : tr("Windows network setup did not complete.");
        publish();
    });
#endif
}

ZapretPanel::~ZapretPanel()
{
#ifdef Q_OS_WIN
    disconnect(&windowsEngine_, nullptr, this, nullptr);
#endif
    if (setup_ && setup_->state() != QProcess::NotRunning) {
        disconnect(setup_.get(), nullptr, this, nullptr);
        setup_->kill();
        if (!setup_->waitForFinished(250)) {
            // After OS authentication the installer may have changed UID. It can
            // finish the already approved setup without holding Devour open.
            static_cast<void>(setup_.release());
        }
    }
}

bool ZapretPanel::start()
{
    const QJsonArray rows{
        row("setup_network", "action", LinuxSetup ? tr("Set up Linux networking") : tr("Set up Windows networking")),
        row("status", "text", tr("Status")),
        row("profile", "select", tr("Profile")),
        row("active_profile", "text", tr("Active profile")),
        row("start", "action", tr("Start")),
        row("apply", "action", tr("Apply profile")),
        row("stop", "action", tr("Stop")),
        row("check_url", "input", tr("Connection check URL")),
        row("check_status", "text", tr("Connection check")),
        row("tune", "action", tr("Find stable profile")),
        row("cancel_tuning", "action", tr("Cancel search")),
        row("tuning_status", "text", tr("Profile search")),
        row("new_profile", "action", tr("New profile")),
        row("edit_profile", "action", tr("Edit profile")),
        row("profile_name", "input", tr("Profile name")),
        row("profile_arguments", "multiline", tr("Profile arguments")),
        row("save_profile", "action", tr("Save profile")),
        row("cancel_profile", "action", tr("Cancel edit")),
        row("error", "text", tr("Issue")),
    };
    if (!channel_.send({{"type", "panel"}, {"title", tr("Zapret")}, {"rows", rows}})) return false;
    published_ = true;
    lastState_ = state();
    return channel_.send({{"type", "state"}, {"rows", lastState_}});
}

QJsonObject ZapretPanel::state() const
{
    const bool settingUp = setupInProgress();
    const bool busy = controller_.busy() || settingUp;
    const bool running = controller_.running();
    const bool tuning = controller_.tuning();
    const bool canConfigure = bundleReady_ && !busy && !editing_;
    const auto selected = controller_.selectedProfile();
    const auto active = controller_.activeProfile();
    QString activeLabel = tr("None");
    bool selectedCustom = false;
    QJsonArray choices;
    if (bundleReady_) {
        for (const auto& entry : controller_.profileOptions()) {
            const auto profile = entry.toMap();
            const auto id = profile.value("id").toString();
            const auto name = profile.value("name").toString();
            choices.append(QJsonObject{{"value", id}, {"label", name}});
            if (id == selected) selectedCustom = profile.value("custom").toBool();
            if (id == active) activeLabel = name;
        }
    }
    const auto status = settingUp ? tr("Waiting for system network setup…")
        : !controller_.supported() ? tr("Zapret is unavailable on this platform.")
        : bundleReady_ && !networkReady_ ? tr("Confirm Windows network setup to use the included engine.")
        : !bundleReady_ ? (LinuxSetup ? tr("Confirm Linux network setup to use the included engine.")
                                     : tr("The packaged Zapret engine is unavailable."))
        : busy && !tuning ? tr("Updating the running process…") : running ? tr("Running") : tr("Stopped");
    const auto problem = errorMessage();
    const auto connection = connectionStatus();
    const auto search = tuningStatus();
    auto profile = value(bundleReady_ ? selected : QString{}, canConfigure && !choices.isEmpty(), bundleReady_);
    profile.insert("options", choices);
    return {
        {"setup_network", action(!busy && !running,
            (LinuxSetup || bundleReady_) && (!networkReady_ || (LinuxSetup && controller_.error() == "launch")))},
        {"status", value(status)},
        {"profile", profile},
        {"active_profile", value(activeLabel, true, bundleReady_)},
        {"start", action(canConfigure && networkReady_ && !running && !selected.isEmpty(), bundleReady_)},
        {"apply", action(canConfigure && running && controller_.applyPending(), bundleReady_)},
        {"stop", action(canConfigure && running, bundleReady_)},
        {"check_url", value(controller_.checkUrl(), canConfigure, bundleReady_)},
        {"check_status", value(connection, true, !connection.isEmpty())},
        {"tune", action(canConfigure && controller_.canTune(), bundleReady_ && !tuning)},
        {"cancel_tuning", action(tuning, tuning)},
        {"tuning_status", value(search, true, !search.isEmpty())},
        {"new_profile", action(canConfigure, bundleReady_ && !editing_)},
        {"edit_profile", action(canConfigure && selectedCustom, bundleReady_ && !editing_ && selectedCustom)},
        {"profile_name", value(draftName_, editing_, editing_)},
        {"profile_arguments", value(draftArguments_, editing_, editing_)},
        {"save_profile", action(editing_, editing_)},
        {"cancel_profile", action(editing_, editing_)},
        {"error", value(problem, true, !problem.isEmpty())},
    };
}

void ZapretPanel::publish()
{
    if (!published_) return;
    const auto snapshot = state();
    if (snapshot == lastState_) return;
    lastState_ = snapshot;
    channel_.send({{"type", "state"}, {"rows", snapshot}});
}

void ZapretPanel::handleEvent(const QString& id, const QJsonValue& data)
{
    const auto control = lastState_.value(id).toObject();
    if (!control.value("enabled").toBool() || !control.value("visible").toBool()) return;
    if (data.isString()) {
        const auto text = data.toString();
        if (id == "profile") controller_.selectProfile(text);
        else if (id == "check_url") controller_.setCheckUrl(text);
        else if (id == "profile_name") draftName_ = text;
        else if (id == "profile_arguments") draftArguments_ = text;
    } else if (data.isNull()) {
#ifdef Q_OS_WIN
        if ((id == "start" || id == "apply") && verifiedWindowsSystemBundle() != controller_.directory()) {
            reloadBundle();
            setupError_ = tr("The protected Windows runtime needs to be set up again.");
            publish();
            return;
        }
#endif
        if (id == "setup_network") prepareNetworking();
        else if (id == "start") controller_.start();
        else if (id == "apply") controller_.applyProfile();
        else if (id == "stop") controller_.stop();
        else if (id == "tune") controller_.tuneProfiles();
        else if (id == "cancel_tuning") controller_.cancelTuning();
        else if (id == "new_profile") edit(false);
        else if (id == "edit_profile") edit(true);
        else if (id == "save_profile" && controller_.saveCustomProfile(editId_, draftName_, draftArguments_)) editing_ = false;
        else if (id == "cancel_profile") editing_ = false;
    }
    publish();
}

void ZapretPanel::edit(const bool existing)
{
    const auto selected = controller_.selectedProfile();
    editId_ = existing ? selected : QString{};
    draftName_.clear();
    if (existing) {
        for (const auto& entry : controller_.profileOptions()) {
            const auto option = entry.toMap();
            if (option.value("id").toString() == selected) draftName_ = option.value("name").toString();
        }
    }
    draftArguments_ = controller_.profileArgumentsText(selected);
    editing_ = true;
}

void ZapretPanel::reloadBundle()
{
    auto bundle = packagedBundle();
    networkReady_ = !bundle.isEmpty();
#ifdef Q_OS_WIN
    if (bundle.isEmpty()) bundle = prepareWindowsUserBundle(dataDirectory_);
    networkReady_ = networkReady_ && windowsEngine_.ready();
#endif
    bundleReady_ = !bundle.isEmpty();
    const auto selected = controller_.selectedProfile();
    if (bundleReady_) controller_.chooseDirectory(QUrl::fromLocalFile(bundle));
    bundleReady_ = bundleReady_ && controller_.directory() == bundle;
    if (bundleReady_ && selected != controller_.selectedProfile() && controller_.profiles().contains(selected))
        controller_.selectProfile(selected);
    networkReady_ = bundleReady_ && networkReady_;
    controller_.setEnabled(networkReady_);
}

bool ZapretPanel::setupInProgress() const
{
#ifdef Q_OS_WIN
    return windowsEngine_.busy();
#else
    return setup_ && setup_->state() != QProcess::NotRunning;
#endif
}

void ZapretPanel::prepareNetworking()
{
    if (controller_.running() || controller_.busy() || setupInProgress()) return;
#ifdef Q_OS_WIN
    setupError_.clear();
    windowsEngine_.begin();
#else
    if (!LinuxSetup) return;
    const QFileInfo helper(QDir(QCoreApplication::applicationDirPath()).filePath("../share/zapret-mod/setup-linux.sh"));
    const QString pkexec = QStringLiteral("/usr/bin/pkexec");
    if (!helper.isExecutable() || !QFileInfo(pkexec).isExecutable() || !expectedQueue()) {
        setupError_ = tr("Linux network setup is unavailable. Check that PolicyKit is installed.");
        return;
    }
    setupError_.clear();
    setup_ = std::make_unique<QProcess>();
    auto* process = setup_.get();
    process->setStandardOutputFile(QProcess::nullDevice());
    process->setStandardErrorFile(QProcess::nullDevice());
    connect(process, &QProcess::errorOccurred, this, [this](const QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            setupError_ = tr("The system authorization request could not be opened.");
            publish();
        }
    });
    connect(process, &QProcess::finished, this, [this](int exitCode, QProcess::ExitStatus exitStatus) {
        reloadBundle();
        if (exitStatus != QProcess::NormalExit || exitCode != 0 || !bundleReady_)
            setupError_ = tr("Linux network setup did not complete.");
        publish();
    });
    process->start(pkexec, {"--disable-internal-agent", helper.canonicalFilePath()});
#endif
}

QString ZapretPanel::errorMessage() const
{
    if (!setupError_.isEmpty()) return setupError_;
    const auto error = controller_.error();
    if (error == "directory") return tr("The packaged Zapret engine is unavailable.");
    if (error == "profile") return tr("Choose a supported profile.");
    if (error == "configuration") return tr("The profile contains unsupported or invalid arguments.");
    if (error == "elevation_cancelled") return tr("System authorization was cancelled.");
    if (error == "already_running") return tr("Another instance of the packet processor is running.");
    if (error == "launch") return tr("The packet processor could not stay running. Check system network setup.");
    if (error == "privileged_manager") return tr("Open Devour as a standard user.");
    if (error == "stop") return tr("The running process could not stop.");
    if (error == "profile_name") return tr("Enter a unique name for the profile.");
    if (error == "profile_limit") return tr("The custom profile limit has been reached.");
    if (error == "switch_restored") return tr("The selected profile failed. The previous profile is running.");
    if (error == "switch_failed") return tr("The selected profile failed and the process is stopped.");
    if (error == "storage") return tr("The settings could not be saved.");
    if (error == "check_url") return tr("Enter an HTTPS address for the check.");
    if (error == "unsupported") return tr("This platform is unsupported.");
    return {};
}

QString ZapretPanel::connectionStatus() const
{
    const auto state = controller_.checkState();
    const auto successes = controller_.checkSuccesses();
    const auto target = controller_.checkSampleTarget();
    if (state == "checking") return tr("Checking the address · %1/%2 requests").arg(controller_.checkSamples()).arg(target);
    if (state == "reachable") return tr("Address reachable · %1/%2 successful").arg(successes).arg(target);
    if (state == "intermittent") return tr("Address intermittently reachable · %1/%2 successful").arg(successes).arg(target);
    if (state == "http_error") return tr("Address returned HTTP %1").arg(controller_.checkStatusCode());
    if (state == "unreachable") return tr("Address unreachable");
    return {};
}

QString ZapretPanel::tuningStatus() const
{
    if (controller_.tuning()) return tr("Checking profile %1 of %2").arg(controller_.tuningIndex()).arg(controller_.tuningTotal());
    const auto state = controller_.tuningState();
    if (state == "selected") return tr("Profile applied · %1/%2 successful checks")
        .arg(controller_.tuningBestSuccesses()).arg(controller_.checkSampleTarget());
    if (state == "no_winner") return tr("No profile passed enough checks.");
    if (state == "cancelled") return tr("Profile search cancelled.");
    if (state == "failed") return tr("Profile search failed.");
    if (!bundleReady_ || !networkReady_) return {};
    if (controller_.checkUrl().isEmpty()) return tr("Enter an HTTPS address to compare profiles.");
    if (controller_.tuningRequiresAdmin()) return tr("Set up Windows networking to compare profiles.");
    return {};
}

} // namespace devour::app
