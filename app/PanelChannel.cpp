#include "app/PanelChannel.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <cstdio>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

namespace devour::app {
namespace {

constexpr qsizetype FrameBytes = 64 * 1024;
constexpr qsizetype InputCharacters = 16 * 1024;

} // namespace

PanelChannel::PanelChannel(QObject* parent) : QObject(parent)
{
#ifdef Q_OS_WIN
    // QSocketNotifier monitors Winsock sockets, not QProcess's anonymous pipe.
    auto* reader = new QTimer(this);
    reader->setInterval(25);
    connect(reader, &QTimer::timeout, this, &PanelChannel::readInput);
    connect(this, &PanelChannel::disconnected, reader, &QTimer::stop);
    reader->start();
#else
    std::signal(SIGPIPE, SIG_IGN);
    auto* reader = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    connect(reader, &QSocketNotifier::activated, this, &PanelChannel::readInput);
    connect(this, &PanelChannel::disconnected, reader, [reader] { reader->setEnabled(false); });
#endif
}

bool PanelChannel::send(const QJsonObject& message)
{
    if (closed_) return false;
    auto bytes = QJsonDocument(message).toJson(QJsonDocument::Compact);
    if (bytes.size() > FrameBytes) {
        close();
        return false;
    }
    bytes.append('\n');
    const auto length = static_cast<std::size_t>(bytes.size());
    if (std::fwrite(bytes.constData(), 1, length, stdout) != length || std::fflush(stdout) != 0) {
        close();
        return false;
    }
    return true;
}

void PanelChannel::readInput()
{
    if (closed_) return;
    char buffer[4096];
#ifdef Q_OS_WIN
    const HANDLE pipe = GetStdHandle(STD_INPUT_HANDLE);
    DWORD available = 0;
    if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) { close(); return; }
    if (available == 0) return;
    DWORD count = 0;
    if (!ReadFile(pipe, buffer, std::min(available, static_cast<DWORD>(sizeof(buffer))), &count, nullptr) || count == 0) {
        close();
        return;
    }
#else
    const auto count = ::read(STDIN_FILENO, buffer, sizeof(buffer));
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (count <= 0) { close(); return; }
#endif
    ingest(QByteArrayView(buffer, static_cast<qsizetype>(count)));
}

void PanelChannel::ingest(QByteArrayView bytes)
{
    static const QRegularExpression idPattern(QStringLiteral(R"(\A[a-z][a-z0-9_]{0,63}\z)"));
    while (!bytes.empty() && !closed_) {
        const auto newline = bytes.indexOf('\n');
        const auto size = newline >= 0 ? newline : bytes.size();
        if (pending_.size() + size > FrameBytes) { close(); return; }
        pending_.append(bytes.first(size));
        if (newline < 0) return;
        bytes = bytes.sliced(newline + 1);

        const auto message = QJsonDocument::fromJson(pending_).object();
        pending_.clear();
        const auto id = message.value("id").toString();
        const auto value = message.value("value");
        if (message.size() != 3 || message.value("type") != "event" || !idPattern.match(id).hasMatch() ||
            (!value.isNull() && (!value.isString() || value.toString().size() > InputCharacters))) {
            close();
            return;
        }
        emit eventReceived(id, value);
    }
}

void PanelChannel::close()
{
    if (closed_) return;
    closed_ = true;
    emit disconnected();
}

} // namespace devour::app
