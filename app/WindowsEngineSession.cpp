#include "app/WindowsEngineSession.h"
#include "app/WindowsRuntime.h"
#include "app/ZapretController.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QRegularExpression>
#include <QStringDecoder>
#include <QThread>
#include <QTimer>
#include <QUuid>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <sddl.h>
#include <shellapi.h>

#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace devour::app {
namespace {

constexpr DWORD ReplyTimeout = 4000;
constexpr DWORD SetupTimeout = 30000;
constexpr int ProfileLimit = 16383;
constexpr DWORD RequestBytes = ProfileLimit * 4;
constexpr quint32 ProtocolMagic = 0x5a454e47;
constexpr auto BrokerSwitch = "--zapret-windows-engine-broker";

enum class ReplyCode : quint32 { ready = 1, setup, started, alreadyRunning, launch };

struct Reply
{
    quint32 magic = ProtocolMagic;
    ReplyCode code;
    quint64 remoteHandle = 0;
};
static_assert(sizeof(Reply) == 16);

class WinHandle
{
public:
    WinHandle() = default;
    explicit WinHandle(HANDLE value)
        : value_(value == INVALID_HANDLE_VALUE ? nullptr : value) {}
    ~WinHandle() { reset(); }
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
    WinHandle(WinHandle&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    WinHandle& operator=(WinHandle&& other) noexcept
    {
        if (this != &other) {
            reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    void reset() { if (const auto previous = std::exchange(value_, nullptr)) CloseHandle(previous); }
    [[nodiscard]] HANDLE get() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }

private:
    HANDLE value_ = nullptr;
};

struct LocalFreeDeleter
{
    void operator()(void* value) const { if (value) LocalFree(value); }
};
using WinMemory = std::unique_ptr<void, LocalFreeDeleter>;

[[nodiscard]] bool alive(HANDLE process)
{
    return process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

[[nodiscard]] quint64 creationTime(HANDLE process)
{
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process, &creation, &exit, &kernel, &user)) return 0;
    return (static_cast<quint64>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime;
}

[[nodiscard]] std::optional<bool> elevated(HANDLE process)
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token)) return std::nullopt;
    const WinHandle owned(token);
    TOKEN_ELEVATION elevation{};
    DWORD used = 0;
    if (!GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &used))
        return std::nullopt;
    return elevation.TokenIsElevated != 0;
}

[[nodiscard]] QString currentUserSid()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    const WinHandle owned(token);
    DWORD required = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &required);
    if (!required) return {};
    std::vector<unsigned char> data(required);
    if (!GetTokenInformation(token, TokenUser, data.data(), required, &required)) return {};
    const auto* user = reinterpret_cast<const TOKEN_USER*>(data.data());
    wchar_t* sid = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sid)) return {};
    const WinMemory sidMemory(sid);
    return QString::fromWCharArray(sid);
}

[[nodiscard]] QString imagePath(HANDLE process)
{
    std::wstring name(32768, L'\0');
    DWORD size = static_cast<DWORD>(name.size());
    if (!QueryFullProcessImageNameW(process, 0, name.data(), &size)) return {};
    return QString::fromWCharArray(name.data(), size);
}

[[nodiscard]] WinHandle pinImage(const std::wstring& path)
{
    WinHandle image(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    BY_HANDLE_FILE_INFORMATION attributes{};
    if (!image || !GetFileInformationByHandle(image.get(), &attributes) ||
        (attributes.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        return WinHandle();
    return image;
}

[[nodiscard]] bool sameSession(DWORD processId)
{
    DWORD self = 0;
    DWORD peer = 0;
    return ProcessIdToSessionId(GetCurrentProcessId(), &self) && self != 0 &&
           ProcessIdToSessionId(processId, &peer) && self == peer;
}

[[nodiscard]] std::wstring pipeName(const QString& id)
{
    return (QStringLiteral(R"(\\.\pipe\DevourVPN.Zapret.Engine.)") + id).toStdWString();
}

[[nodiscard]] WinHandle createServerPipe(const std::wstring& name)
{
    const auto sid = currentUserSid();
    if (sid.isEmpty()) return WinHandle();
    const auto acl = (QStringLiteral("D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;") + sid + ')').toStdWString();
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
        return WinHandle();
    const WinMemory security(descriptor);
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};
    return WinHandle(CreateNamedPipeW(name.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, RequestBytes, RequestBytes, 0, &attributes));
}

[[nodiscard]] bool finishIo(HANDLE pipe, OVERLAPPED& operation, DWORD& transferred,
                            DWORD timeout, HANDLE peer, HANDLE cancelled = nullptr)
{
    std::array<HANDLE, 3> handles{operation.hEvent, peer, cancelled};
    const DWORD count = cancelled ? 3 : 2;
    if (WaitForMultipleObjects(count, handles.data(), FALSE, timeout) == WAIT_OBJECT_0)
        return GetOverlappedResult(pipe, &operation, &transferred, FALSE) != 0;

    // Completion must be consumed before the stack OVERLAPPED and buffer die.
    CancelIoEx(pipe, &operation);
    GetOverlappedResult(pipe, &operation, &transferred, TRUE);
    return false;
}

[[nodiscard]] bool acceptPipe(HANDLE pipe, HANDLE peer, HANDLE cancel)
{
    const WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return false;
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    if (ConnectNamedPipe(pipe, &operation)) return true;
    const auto error = GetLastError();
    DWORD transferred = 0;
    return error == ERROR_PIPE_CONNECTED ||
           (error == ERROR_IO_PENDING &&
            finishIo(pipe, operation, transferred, SetupTimeout, peer, cancel));
}

[[nodiscard]] QByteArray readMessage(HANDLE pipe, DWORD maxBytes, DWORD timeout, HANDLE peer,
                                     HANDLE cancel = nullptr)
{
    const WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return {};
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    QByteArray bytes(maxBytes, Qt::Uninitialized);
    DWORD used = 0;
    if (ReadFile(pipe, bytes.data(), maxBytes, nullptr, &operation)) {
        if (!GetOverlappedResult(pipe, &operation, &used, FALSE)) return {};
    } else {
        if (GetLastError() != ERROR_IO_PENDING ||
            !finishIo(pipe, operation, used, timeout, peer, cancel))
            return {};
    }
    bytes.resize(used);
    return bytes;
}

[[nodiscard]] bool writeMessage(HANDLE pipe, QByteArrayView data, HANDLE peer)
{
    if (data.isEmpty() || data.size() > RequestBytes) return false;
    const WinHandle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return false;
    OVERLAPPED operation{};
    operation.hEvent = event.get();
    const auto length = static_cast<DWORD>(data.size());
    DWORD used = 0;
    if (WriteFile(pipe, data.data(), length, nullptr, &operation)) {
        if (!GetOverlappedResult(pipe, &operation, &used, FALSE)) return false;
    } else {
        if (GetLastError() != ERROR_IO_PENDING ||
            !finishIo(pipe, operation, used, ReplyTimeout, peer))
            return false;
    }
    return length == used;
}

[[nodiscard]] std::optional<Reply> readReply(HANDLE pipe, DWORD timeout, HANDLE peer,
                                             HANDLE cancel = nullptr)
{
    const auto bytes = readMessage(pipe, sizeof(Reply), timeout, peer, cancel);
    if (bytes.size() != sizeof(Reply)) return std::nullopt;
    Reply reply{};
    std::memcpy(&reply, bytes.constData(), sizeof(reply));
    return reply.magic == ProtocolMagic ? std::optional(reply) : std::nullopt;
}

[[nodiscard]] bool writeReply(HANDLE pipe, HANDLE peer, ReplyCode code, HANDLE target = nullptr)
{
    const Reply reply{ProtocolMagic, code, reinterpret_cast<quintptr>(target)};
    return writeMessage(pipe, QByteArrayView(reinterpret_cast<const char*>(&reply), sizeof(reply)), peer);
}

struct StartupResult
{
    WinHandle pipe;
    WinHandle helper;
    QString error = QStringLiteral("setup");
};

void connectElevatedBroker(StartupResult& result, HANDLE cancelled)
{
    const auto id = QUuid::createUuid().toString(QUuid::Id128);
    const auto module = imagePath(GetCurrentProcess());
    const auto stamp = creationTime(GetCurrentProcess());
    if (module.isEmpty() || !stamp || elevated(GetCurrentProcess()) != false) return;
    auto pipe = createServerPipe(pipeName(id));
    if (!pipe || WaitForSingleObject(cancelled, 0) != WAIT_TIMEOUT) return;

    const auto parameters = (QStringList{
        QString::fromLatin1(BrokerSwitch), id, QString::number(GetCurrentProcessId()),
        QString::number(stamp)}.join(' ')).toStdWString();
    const auto executable = module.toStdWString();
    const auto heldWorker = pinImage(executable);
    if (!heldWorker) return;

    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (FAILED(com)) return;
    SHELLEXECUTEINFOW shell{};
    shell.cbSize = sizeof(shell);
    shell.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    shell.lpVerb = L"runas";
    shell.lpFile = executable.c_str();
    shell.lpParameters = parameters.c_str();
    shell.nShow = SW_HIDE;
    const bool launched = ShellExecuteExW(&shell) != 0;
    const auto error = launched ? ERROR_SUCCESS : GetLastError();
    CoUninitialize();

    if (!launched) {
        if (error == ERROR_CANCELLED) result.error = QStringLiteral("elevation_cancelled");
        return;
    }
    WinHandle helper(shell.hProcess);
    if (!helper || WaitForSingleObject(cancelled, 0) != WAIT_TIMEOUT ||
        !acceptPipe(pipe.get(), helper.get(), cancelled))
        return;

    ULONG clientProcess = 0;
    if (!GetNamedPipeClientProcessId(pipe.get(), &clientProcess) ||
        clientProcess != GetProcessId(helper.get()) || !alive(helper.get()) ||
        !sameSession(clientProcess))
        return;

    const auto handshake = readReply(pipe.get(), SetupTimeout, helper.get(), cancelled);
    if (!handshake || handshake->code != ReplyCode::ready || handshake->remoteHandle) return;
    result.pipe = std::move(pipe);
    result.helper = std::move(helper);
    result.error.clear();
}

[[nodiscard]] WinHandle connectToParent(const std::wstring& name)
{
    return WinHandle(CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION,
        nullptr));
}

[[nodiscard]] std::wstring quoteArgument(const QString& argument)
{
    std::wstring result(1, L'"');
    size_t slashes = 0;
    for (const auto character : argument.toStdWString()) {
        if (character == L'\\') {
            ++slashes;
            continue;
        }
        result.append(character == L'"' ? 2 * slashes + 1 : slashes, L'\\');
        slashes = 0;
        result.push_back(character);
    }
    result.append(2 * slashes, L'\\');
    result.push_back(L'"');
    return result;
}

[[nodiscard]] std::wstring systemEnvironment()
{
    std::wstring root(32768, L'\0');
    const auto size = GetWindowsDirectoryW(root.data(), static_cast<UINT>(root.size()));
    if (size == 0 || size >= root.size()) return {};
    root.resize(size);
    std::wstring environment = L"PATH=" + root + L"\\System32";
    environment.push_back(L'\0');
    environment += L"SystemRoot=" + root;
    environment.push_back(L'\0');
    environment += L"windir=" + root;
    environment.push_back(L'\0');
    environment.push_back(L'\0');
    return environment;
}

[[nodiscard]] WinHandle createEngineJob()
{
    WinHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                         &limits, sizeof(limits)))
        return WinHandle();
    return job;
}

struct EngineProcess
{
    WinHandle process;
    HANDLE handleInParent = nullptr;
};

[[nodiscard]] EngineProcess startVerifiedEngine(const QString& rawArgs, HANDLE parent, HANDLE pipe, HANDLE job)
{
    if (!alive(parent) || rawArgs.isEmpty() || rawArgs.size() > ProfileLimit) return {};
    const auto protectedBundle = verifiedWindowsSystemBundle();
    if (protectedBundle.isEmpty()) return {};
    const auto profile = ZapretController::resolveEngineProfile(protectedBundle, rawArgs);
    const auto bin = QDir(protectedBundle).filePath(QStringLiteral("bin"));
    const auto expected = QDir(bin).filePath(QStringLiteral("winws.exe"));
    if (!profile || QDir::cleanPath(profile->executable).compare(expected, Qt::CaseInsensitive) != 0 ||
        QDir::cleanPath(profile->workingDirectory).compare(bin, Qt::CaseInsensitive) != 0)
        return {};

    const auto executablePath = QDir::toNativeSeparators(expected);
    const auto executable = executablePath.toStdWString();
    const auto heldEngine = pinImage(executable);
    if (!heldEngine) return {};
    const auto directory = QDir::toNativeSeparators(bin).toStdWString();
    auto command = quoteArgument(executablePath);
    for (const auto& argument : profile->arguments) {
        command.push_back(L' ');
        command += quoteArgument(argument);
    }
    auto environment = systemEnvironment();
    if (environment.empty()) return {};

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION processInfo{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_SUSPENDED | CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        environment.data(), directory.c_str(), &startup, &processInfo))
        return {};

    WinHandle process(processInfo.hProcess);
    const WinHandle thread(processInfo.hThread);
    if (!AssignProcessToJobObject(job, process.get()) || !alive(parent) || !PeekNamedPipe(pipe, nullptr, 0, nullptr, nullptr, nullptr)) {
        TerminateProcess(process.get(), ERROR_CANCELLED);
        return {};
    }
    if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
        TerminateProcess(process.get(), ERROR_CANCELLED);
        return {};
    }
    HANDLE remote = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), process.get(), parent, &remote,
                         PROCESS_TERMINATE | SYNCHRONIZE, FALSE, 0)) {
        TerminateProcess(process.get(), ERROR_CANCELLED);
        return {};
    }
    return {std::move(process), remote};
}

int serveEngineRequests(HANDLE pipe, HANDLE parent, HANDLE job)
{
    WinHandle engine;
    while (alive(parent)) {
        const auto request = readMessage(pipe, RequestBytes, INFINITE, parent);
        if (request.isEmpty()) break;
        if (alive(engine.get())) {
            if (!writeReply(pipe, parent, ReplyCode::alreadyRunning)) break;
            continue;
        }
        QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
        const QString raw = decoder(request);
        auto starting = decoder.hasError() ? EngineProcess{} : startVerifiedEngine(raw, parent, pipe, job);
        if (!starting.process) {
            if (!writeReply(pipe, parent, ReplyCode::launch)) break;
            continue;
        }
        engine = std::move(starting.process);
        if (!writeReply(pipe, parent, ReplyCode::started, starting.handleInParent)) {
            DuplicateHandle(parent, starting.handleInParent, nullptr, nullptr, 0, FALSE,
                            DUPLICATE_CLOSE_SOURCE);
            break;
        }
    }
    return 0;
}

} // namespace

struct WindowsEngineSession::Private
{
    WinHandle pipe;
    WinHandle helper;
    std::shared_ptr<WinHandle> cancel;
    QTimer monitor;
    QString error;
    bool pending = false;
};

WindowsEngineSession::WindowsEngineSession(QObject* parent)
    : QObject(parent), d_(std::make_unique<Private>())
{
    d_->monitor.setInterval(250);
    connect(&d_->monitor, &QTimer::timeout, this, [this] {
        if (d_->helper && !alive(d_->helper.get())) {
            d_->monitor.stop();
            d_->pipe.reset();
            d_->helper.reset();
            d_->error = QStringLiteral("setup");
            emit changed();
        }
    });
}

WindowsEngineSession::~WindowsEngineSession()
{
    if (d_->cancel && *d_->cancel) SetEvent(d_->cancel->get());
}

void WindowsEngineSession::begin()
{
    if (ready() || busy()) return;
    d_->pipe.reset();
    d_->helper.reset();
    d_->monitor.stop();
    d_->cancel = std::make_shared<WinHandle>(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!*d_->cancel) {
        d_->error = QStringLiteral("setup");
        emit changed();
        return;
    }
    d_->pending = true;
    d_->error.clear();
    auto result = std::make_shared<StartupResult>();
    auto* thread = QThread::create([result, cancel = d_->cancel] {
        connectElevatedBroker(*result, cancel->get());
    });
    connect(thread, &QThread::finished, this, [this, result] {
        d_->pending = false;
        d_->cancel.reset();
        d_->pipe = std::move(result->pipe);
        d_->helper = std::move(result->helper);
        d_->error = result->error;
        if (ready()) d_->monitor.start();
        emit changed();
    });
    connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
    emit changed();
}

bool WindowsEngineSession::ready() const
{
    return d_->pipe && alive(d_->helper.get());
}

bool WindowsEngineSession::busy() const { return d_->pending; }
QString WindowsEngineSession::error() const { return d_->error; }

void* WindowsEngineSession::startEngine(const QString& rawArgs)
{
    if (!ready() || rawArgs.isEmpty() || rawArgs.size() > ProfileLimit) return nullptr;

    const auto pipe = d_->pipe.get();
    const auto peer = d_->helper.get();
    const auto bytes = rawArgs.toUtf8();
    const auto reply = writeMessage(pipe, bytes, peer) ? readReply(pipe, ReplyTimeout, peer) : std::nullopt;
    if (reply && reply->code == ReplyCode::started && reply->remoteHandle &&
        reply->remoteHandle <= (std::numeric_limits<quintptr>::max)()) {
        d_->error.clear();
        return reinterpret_cast<void*>(static_cast<quintptr>(reply->remoteHandle));
    }

    const bool validFailure = reply && !reply->remoteHandle &&
        (reply->code == ReplyCode::alreadyRunning || reply->code == ReplyCode::launch);
    d_->error = validFailure && reply->code == ReplyCode::alreadyRunning
        ? QStringLiteral("already_running") : QStringLiteral("launch");
    // A reply timeout could leave a started process awaiting its owner. Closing
    // the authenticated channel causes the helper to tear down its job instead.
    if (!validFailure) {
        d_->monitor.stop();
        d_->pipe.reset();
        d_->helper.reset();
        QTimer::singleShot(0, this, [this] { emit changed(); });
    }
    return nullptr;
}

int runWindowsEngineBroker(const QStringList& arguments)
{
    if (arguments.size() != 5 || arguments[1] != QString::fromLatin1(BrokerSwitch) ||
        elevated(GetCurrentProcess()) != true)
        return 2;

    static const QRegularExpression idPattern(QStringLiteral(R"(\A[0-9a-f]{32}\z)"));
    bool pidValid = false;
    bool stampValid = false;
    const auto pid = arguments[3].toUInt(&pidValid);
    const auto stamp = arguments[4].toULongLong(&stampValid);
    if (!idPattern.match(arguments[2]).hasMatch() || !pidValid || !pid ||
        !stampValid || !stamp || !sameSession(pid))
        return 2;

    auto pipe = connectToParent(pipeName(arguments[2]));
    ULONG kernelPid = 0;
    if (!pipe || !GetNamedPipeServerProcessId(pipe.get(), &kernelPid) || kernelPid != pid)
        return 2;
    const WinHandle parent(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE |
                                       SYNCHRONIZE, FALSE, pid));
    if (!parent || !alive(parent.get()) || creationTime(parent.get()) != stamp ||
        elevated(parent.get()) != false)
        return 2;
    const auto parentImage = imagePath(parent.get());
    const auto selfImage = imagePath(GetCurrentProcess());
    if (parentImage.isEmpty() || selfImage.isEmpty() ||
        parentImage.compare(selfImage, Qt::CaseInsensitive) != 0)
        return 2;

    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(pipe.get(), &mode, nullptr, nullptr)) return 2;
    auto job = createEngineJob();
    if (!job || (verifiedWindowsSystemBundle().isEmpty() &&
                 (!installWindowsSystemBundle() || verifiedWindowsSystemBundle().isEmpty()))) {
        (void)writeReply(pipe.get(), parent.get(), ReplyCode::setup);
        return 1;
    }
    if (!writeReply(pipe.get(), parent.get(), ReplyCode::ready)) return 1;
    return serveEngineRequests(pipe.get(), parent.get(), job.get());
}

} // namespace devour::app
