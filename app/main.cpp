#include "app/ZapretController.h"

#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QLockFile>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QStandardPaths>
#include <QVBoxLayout>
#include <QWidget>

using devour::app::ZapretController;

namespace {

bool migrateSettings(const QString& target)
{
#ifdef Q_OS_WIN
    if (QFile::exists(target)) return true;
    const auto localData = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (localData.isEmpty()) return true;
    QFile legacy(QDir(localData).filePath("Devour/Devour/zapret.ini"));
    if (!legacy.exists()) return true;

    constexpr qint64 maxSettingsSize = 4 * 1024 * 1024;
    if (!legacy.open(QIODevice::ReadOnly) || legacy.size() > maxSettingsSize) return false;
    const auto bytes = legacy.read(maxSettingsSize + 1);
    if (legacy.error() != QFileDevice::NoError || bytes.size() > maxSettingsSize) return false;
    QSaveFile replacement(target);
    return replacement.open(QIODevice::WriteOnly) && replacement.write(bytes) == bytes.size() &&
        replacement.commit();
#else
    Q_UNUSED(target);
    return true;
#endif
}

class ZapretWindow final : public QWidget {
    Q_OBJECT

public:
    explicit ZapretWindow(ZapretController& controller) : controller_(controller)
    {
        setWindowTitle(tr("Zapret profile manager"));
        setMinimumWidth(500);
        resize(620, sizeHint().height());

        auto* layout = new QVBoxLayout(this);
        auto* form = new QFormLayout;
        auto* folder = new QHBoxLayout;
        folder->addWidget(directory_, 1);
        folder->addWidget(chooseFolder_);
        auto* profiles = new QHBoxLayout;
        profiles->addWidget(profile_, 1);
        profiles->addWidget(addProfile_);
        profiles->addWidget(editProfile_);
        auto* check = new QHBoxLayout;
        check->addWidget(checkAddress_, 1);
        check->addWidget(configureCheck_);
        form->addRow(tr("&Bundle folder"), folder);
        form->addRow(tr("&Profile"), profiles);
        form->addRow(tr("Checking address"), check);
        form->addRow(tr("Active profile"), activeProfile_);
        layout->addLayout(form);

        auto* actions = new QHBoxLayout;
        actions->addWidget(start_);
        actions->addWidget(apply_);
        actions->addWidget(stop_);
        actions->addStretch();
        actions->addWidget(tune_);
        layout->addLayout(actions);
        for (auto* message : {state_, checkStatus_, tuningStatus_, error_}) {
            message->setTextFormat(Qt::PlainText);
            message->setWordWrap(true);
            layout->addWidget(message);
        }
        directory_->setReadOnly(true);
        directory_->setPlaceholderText(tr("Choose a local Zapret bundle"));
        checkAddress_->setReadOnly(true);
        checkAddress_->setPlaceholderText(tr("Not configured"));
        activeProfile_->setTextFormat(Qt::PlainText);

        connect(chooseFolder_, &QPushButton::clicked, this, [this] {
            const auto directory = QFileDialog::getExistingDirectory(this, tr("Choose the bundle folder"),
                controller_.directory());
            if (!directory.isEmpty()) controller_.chooseDirectory(QUrl::fromLocalFile(directory));
        });
        connect(profile_, &QComboBox::activated, this, [this](const int index) {
            controller_.selectProfile(profile_->itemData(index).toString());
        });
        connect(addProfile_, &QPushButton::clicked, this, [this] { editCustomProfile(false); });
        connect(editProfile_, &QPushButton::clicked, this, [this] { editCustomProfile(true); });
        connect(configureCheck_, &QPushButton::clicked, this, &ZapretWindow::configureCheck);
        connect(start_, &QPushButton::clicked, &controller_, &ZapretController::start);
        connect(apply_, &QPushButton::clicked, &controller_, &ZapretController::applyProfile);
        connect(stop_, &QPushButton::clicked, &controller_, &ZapretController::stop);
        connect(tune_, &QPushButton::clicked, this, [this] {
            if (controller_.tuning()) controller_.cancelTuning();
            else controller_.tuneProfiles();
        });
        connect(&controller_, &ZapretController::changed, this, &ZapretWindow::refresh);
        connect(&controller_, &ZapretController::checkChanged, this, &ZapretWindow::refresh);
        refresh();
    }

private:
    [[nodiscard]] QString errorMessage() const
    {
        const auto error = controller_.error();
        if (error == "directory") {
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
            return tr("Choose a bundle folder containing an executable nfq/nfqws or bin/nfqws.");
#else
            return tr("Choose a bundle folder containing bin/winws.exe.");
#endif
        }
        if (error == "profile") return tr("Choose a supported profile.");
        if (error == "configuration") return tr("The profile contains unsupported or invalid arguments.");
        if (error == "elevation_cancelled") return tr("Windows elevation was cancelled.");
        if (error == "already_running") return tr("Stop the other running instance of the packet processor first.");
        if (error == "launch") {
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
            return tr("nfqws could not stay running. Check the bundle, NFQUEUE configuration and permissions.");
#else
            return tr("The profile could not start.");
#endif
        }
        if (error == "privileged_manager") return tr("Open this profile manager as a standard user.");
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

    [[nodiscard]] QString connectionStatus() const
    {
        const auto state = controller_.checkState();
        const auto successes = controller_.checkSuccesses();
        const auto target = controller_.checkSampleTarget();
        if (state == "checking") return tr("Checking the address · %1/%2 requests")
            .arg(controller_.checkSamples()).arg(target);
        if (state == "reachable") return tr("Address reachable · %1/%2 successful").arg(successes).arg(target);
        if (state == "intermittent") return tr("Address intermittently reachable · %1/%2 successful")
            .arg(successes).arg(target);
        if (state == "http_error") return tr("Address returned HTTP %1").arg(controller_.checkStatusCode());
        if (state == "unreachable") return tr("Address unreachable");
        return {};
    }

    [[nodiscard]] QString tuningStatus() const
    {
        if (controller_.tuning()) return tr("Checking profile %1 of %2")
            .arg(controller_.tuningIndex()).arg(controller_.tuningTotal());
        const auto state = controller_.tuningState();
        if (state == "selected") return tr("Profile applied · %1/%2 successful checks")
            .arg(controller_.tuningBestSuccesses()).arg(controller_.checkSampleTarget());
        if (state == "no_winner") return tr("No profile passed enough checks.");
        if (state == "cancelled") return tr("Profile search cancelled.");
        if (state == "failed") return tr("Profile search failed.");
        if (controller_.directory().isEmpty()) return {};
        if (controller_.checkUrl().isEmpty()) return tr("Configure an HTTPS address to compare profiles.");
        if (controller_.tuningRequiresAdmin()) return tr("Start this manager as administrator to compare profiles.");
        return {};
    }

    void refresh()
    {
        const bool busy = controller_.busy();
        const bool running = controller_.running();
        const bool supported = controller_.supported();
        const auto availableProfiles = controller_.profileOptions();
        const auto selected = controller_.selectedProfile();
        const auto active = controller_.activeProfile();
        if (availableProfiles != profiles_) {
            const QSignalBlocker blocker(profile_);
            profile_->clear();
            for (const auto& entry : availableProfiles) {
                const auto option = entry.toMap();
                profile_->addItem(option.value("name").toString(), option.value("id"));
            }
            profiles_ = availableProfiles;
        }
        profile_->setCurrentIndex(profile_->findData(selected));
        const auto selectedIndex = profile_->currentIndex();
        const auto activeIndex = profile_->findData(active);
        directory_->setText(QDir::toNativeSeparators(controller_.directory()));
        checkAddress_->setText(controller_.checkUrl());
        activeProfile_->setText(activeIndex >= 0 ? profile_->itemText(activeIndex) : tr("None"));
        chooseFolder_->setEnabled(supported && !busy && !running);
        profile_->setEnabled(supported && !busy && profile_->count() > 0);
        addProfile_->setEnabled(supported && !busy && !controller_.directory().isEmpty());
        editProfile_->setEnabled(supported && !busy && selectedIndex >= 0 &&
            profiles_.at(selectedIndex).toMap().value("custom").toBool());
        configureCheck_->setEnabled(supported && !busy);
        start_->setEnabled(supported && !busy && !running && selectedIndex >= 0);
        apply_->setEnabled(supported && !busy && running && controller_.applyPending());
        stop_->setEnabled(supported && !busy && running);
        tune_->setEnabled(controller_.tuning() || controller_.canTune());
        tune_->setText(controller_.tuning() ? tr("&Cancel search") : tr("&Find stable profile"));
        state_->setText(!supported ? tr("This platform is unsupported.")
            : busy && !controller_.tuning() ? tr("Updating the running process…")
            : running ? tr("Running") : tr("Stopped"));
        checkStatus_->setText(connectionStatus());
        tuningStatus_->setText(tuningStatus());
        error_->setText(errorMessage());
        for (auto* message : {checkStatus_, tuningStatus_, error_})
            message->setVisible(!message->text().isEmpty());
    }

    void editCustomProfile(const bool edit)
    {
        const auto id = edit ? controller_.selectedProfile() : QString{};
        QDialog dialog(this);
        dialog.setWindowTitle(edit ? tr("Edit custom profile") : tr("New custom profile"));
        auto* layout = new QVBoxLayout(&dialog);
        auto* form = new QFormLayout;
        auto* name = new QLineEdit(edit ? profile_->currentText() : QString{});
        auto* parameters = new QPlainTextEdit(controller_.profileArgumentsText(controller_.selectedProfile()));
        parameters->setMinimumSize(480, 160);
        form->addRow(tr("&Name"), name);
        form->addRow(tr("&Arguments"), parameters);
        layout->addLayout(form);
        auto* message = new QLabel;
        message->setTextFormat(Qt::PlainText);
        message->setWordWrap(true);
        layout->addWidget(message);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, [this, &dialog, id, name, parameters, message] {
            if (controller_.saveCustomProfile(id, name->text(), parameters->toPlainText())) dialog.accept();
            else message->setText(errorMessage());
        });
        dialog.exec();
    }

    void configureCheck()
    {
        bool confirmed = false;
        const auto address = QInputDialog::getText(this, tr("Configure the connection check"),
            tr("HTTPS address (leave empty to turn off checks)"), QLineEdit::Normal,
            controller_.checkUrl(), &confirmed);
        if (confirmed) controller_.setCheckUrl(address);
    }

    ZapretController& controller_;
    QVariantList profiles_;
    QLineEdit* directory_ = new QLineEdit;
    QLineEdit* checkAddress_ = new QLineEdit;
    QComboBox* profile_ = new QComboBox;
    QPushButton* chooseFolder_ = new QPushButton(tr("&Browse…"));
    QPushButton* addProfile_ = new QPushButton(tr("&New…"));
    QPushButton* editProfile_ = new QPushButton(tr("&Edit…"));
    QPushButton* configureCheck_ = new QPushButton(tr("&Configure…"));
    QPushButton* start_ = new QPushButton(tr("&Start"));
    QPushButton* apply_ = new QPushButton(tr("&Apply profile"));
    QPushButton* stop_ = new QPushButton(tr("S&top"));
    QPushButton* tune_ = new QPushButton(tr("&Find stable profile"));
    QLabel* activeProfile_ = new QLabel;
    QLabel* state_ = new QLabel;
    QLabel* checkStatus_ = new QLabel;
    QLabel* tuningStatus_ = new QLabel;
    QLabel* error_ = new QLabel;
};

} // namespace

int main(int argc, char** argv)
{
    QApplication application(argc, argv);
    QApplication::setApplicationName("ZapretMod");
    QApplication::setApplicationDisplayName("Zapret for Devour");
    QApplication::setApplicationVersion(ZAPRET_MOD_VERSION);
    QApplication::setOrganizationName("DevourVPN");

    const auto dataDirectory = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (dataDirectory.isEmpty() || !QDir().mkpath(dataDirectory)) {
        QMessageBox::critical(nullptr, "Zapret", QObject::tr("The local settings folder is unavailable."));
        return 1;
    }
    QLockFile lock(QDir(dataDirectory).filePath("instance.lock"));
    if (!lock.tryLock()) {
        QMessageBox::information(nullptr, "Zapret", QObject::tr("The profile manager is already open for this user."));
        return 1;
    }
    const auto settings = QDir(dataDirectory).filePath("settings.ini");
    if (!migrateSettings(settings)) {
        QMessageBox::warning(nullptr, "Zapret", QObject::tr("Previous settings could not be imported."));
    }
    ZapretController controller(settings);
    controller.setEnabled(true);
    ZapretWindow window(controller);
    window.show();
    return application.exec();
}

#include "main.moc"
