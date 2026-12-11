#pragma once

#include <QObject>
#include <QStringList>

#include <memory>

namespace devour::app {

class WindowsEngineSession final : public QObject
{
    Q_OBJECT

public:
    explicit WindowsEngineSession(QObject* parent = nullptr);
    ~WindowsEngineSession() override;

    void begin();
    [[nodiscard]] bool ready() const;
    [[nodiscard]] bool busy() const;
    [[nodiscard]] QString error() const;
    // The caller owns the returned PROCESS_TERMINATE | SYNCHRONIZE handle.
    [[nodiscard]] void* startEngine(const QString& rawArgs);

signals:
    void changed();

private:
    struct Private;
    std::unique_ptr<Private> d_;
};

int runWindowsEngineBroker(const QStringList& arguments);

} // namespace devour::app
