#pragma once

#include <QByteArray>
#include <QJsonValue>
#include <QObject>

class QJsonObject;

namespace devour::app {

class PanelChannel final : public QObject {
    Q_OBJECT

public:
    explicit PanelChannel(QObject* parent = nullptr);
    bool send(const QJsonObject& message);

signals:
    void eventReceived(const QString& id, const QJsonValue& value);
    void disconnected();

private:
    void readInput();
    void ingest(QByteArrayView bytes);
    void close();

    QByteArray pending_;
    bool closed_ = false;
};

} // namespace devour::app
