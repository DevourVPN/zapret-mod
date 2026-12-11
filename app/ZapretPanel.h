#pragma once

#include "app/PanelChannel.h"
#include "app/ZapretController.h"

#ifdef Q_OS_WIN
#include "app/WindowsEngineSession.h"
#endif

#include <QJsonObject>
#include <QProcess>

#include <memory>

namespace devour::app {

class ZapretPanel final : public QObject {
    Q_OBJECT

public:
    ZapretPanel(PanelChannel& channel, const QString& settingsPath);
    ~ZapretPanel() override;
    bool start();

private:
    [[nodiscard]] QJsonObject state() const;
    [[nodiscard]] QString errorMessage() const;
    [[nodiscard]] QString connectionStatus() const;
    [[nodiscard]] QString tuningStatus() const;
    void publish();
    void handleEvent(const QString& id, const QJsonValue& value);
    void edit(bool existing);
    void reloadBundle();
    void prepareNetworking();
    [[nodiscard]] bool setupInProgress() const;

    PanelChannel& channel_;
#ifdef Q_OS_WIN
    WindowsEngineSession windowsEngine_;
#endif
    ZapretController controller_;
    const QString dataDirectory_;
    std::unique_ptr<QProcess> setup_;
    QJsonObject lastState_;
    QString setupError_;
    QString editId_;
    QString draftName_;
    QString draftArguments_;
    bool bundleReady_ = false;
    bool networkReady_ = false;
    bool editing_ = false;
    bool published_ = false;
};

} // namespace devour::app
