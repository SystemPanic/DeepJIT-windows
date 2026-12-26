#pragma once

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <string>

#ifdef _WIN32
// NOTES: keep <windows.h> from defining `min`/`max` macros, which would break
// `std::numeric_limits<T>::max()` / `time_point::max()` here and in includers
#ifndef NOMINMAX
#define NOMINMAX
#define DJ_COMMAND_UNDEF_NOMINMAX
#endif
#include <windows.h>
#ifdef DJ_COMMAND_UNDEF_NOMINMAX
#undef NOMINMAX
#undef DJ_COMMAND_UNDEF_NOMINMAX
#endif
#include <vector>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <deep_jit/utils/exception.hpp>

#ifndef _WIN32
extern char** environ;
#endif

namespace deep_jit {

namespace detail {

inline std::chrono::steady_clock::time_point make_deadline(const std::chrono::milliseconds timeout) {
    // NOTES: parenthesized to stay safe if <windows.h> was included elsewhere without NOMINMAX
    return timeout.count() == 0 ? (std::chrono::steady_clock::time_point::max)()
                                : std::chrono::steady_clock::now() + timeout;
}

inline int to_exit_code(const int status) {
#ifdef _WIN32
    // NOTES: on Windows, the status is the child's exit code directly (from GetExitCodeProcess)
    return status;
#else
    // NOTES: if the child was killed by a signal (e.g., SIGINT from Ctrl+C),
    // WEXITSTATUS would incorrectly return 0. Treat signal death as failure.
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
}

#ifdef _WIN32

class unique_handle {
public:
    unique_handle() = default;
    explicit unique_handle(const HANDLE handle) : handle_(handle) {}
    ~unique_handle() { reset(); }
    unique_handle(const unique_handle&) = delete;
    unique_handle& operator=(const unique_handle&) = delete;

    HANDLE get() const { return handle_; }
    HANDLE* out() { reset(); return &handle_; }
    bool valid() const { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }
    void reset(const HANDLE handle = nullptr) {
        if (valid())
            CloseHandle(handle_);
        handle_ = handle;
    }

private:
    HANDLE handle_ = nullptr;
};

inline std::string get_shell_path() {
    // NOTES: same shell `_popen` uses (`%ComSpec%`, normally `C:\Windows\System32\cmd.exe`)
    std::array<char, MAX_PATH> buffer;
    const auto length = GetEnvironmentVariableA("ComSpec", buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length > 0 && length < buffer.size())
        return std::string(buffer.data(), length);
    return "cmd.exe";
}

// NOTES: the child inherits the parent's stdin, like `posix_spawn` without a stdin action.
// Falls back to `NUL` if the parent has no usable stdin (e.g., a GUI process)
inline HANDLE make_child_stdin(SECURITY_ATTRIBUTES& attributes) {
    const auto parent_stdin = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE duplicated = nullptr;
    if (parent_stdin != nullptr && parent_stdin != INVALID_HANDLE_VALUE &&
        DuplicateHandle(GetCurrentProcess(), parent_stdin, GetCurrentProcess(), &duplicated, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return duplicated;
    return CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, OPEN_EXISTING, 0, nullptr);
}

inline int run_process(std::string& command, const std::chrono::milliseconds timeout, std::string& output) {
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    unique_handle read_pipe, write_pipe, child_stdin, process, job;
    DJ_HOST_ASSERT(CreatePipe(read_pipe.out(), write_pipe.out(), &attributes, 0) != 0, "command pipe failed");
    bool running = false;
    try {
        // NOTES: equivalent of `O_CLOEXEC` on the read end, the child only gets the write end
        DJ_HOST_ASSERT(SetHandleInformation(read_pipe.get(), HANDLE_FLAG_INHERIT, 0) != 0, "command pipe setup failed");
        child_stdin.reset(make_child_stdin(attributes));
        DJ_HOST_ASSERT(child_stdin.valid(), "command stdin setup failed");

        // NOTES: restrict inheritance to exactly these handles, so concurrent spawns from other
        // threads cannot keep our pipe open (same purpose as `O_CLOEXEC` + `dup2` on Linux)
        SIZE_T attribute_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
        std::vector<char> attribute_buffer(attribute_size);
        const auto attribute_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attribute_buffer.data());
        DJ_HOST_ASSERT(InitializeProcThreadAttributeList(attribute_list, 1, 0, &attribute_size) != 0,
                       "command attribute list failed");
        HANDLE inherited[] = {write_pipe.get(), child_stdin.get()};
        BOOL success = UpdateProcThreadAttribute(attribute_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                 inherited, sizeof(inherited), nullptr, nullptr);

        STARTUPINFOEXA startup_info{};
        startup_info.StartupInfo.cb = sizeof(startup_info);
        startup_info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        startup_info.StartupInfo.hStdInput = child_stdin.get();
        startup_info.StartupInfo.hStdOutput = write_pipe.get();
        startup_info.StartupInfo.hStdError = write_pipe.get();
        startup_info.lpAttributeList = attribute_list;

        // NOTES: `/s /c "..."` makes cmd strip exactly the outer quotes, so commands with quoted paths work
        std::string command_line = "\"" + get_shell_path() + "\" /s /c \"" + command + "\"";
        PROCESS_INFORMATION process_info{};
        DWORD error = 0;
        if (success)
            success = CreateProcessA(nullptr, command_line.data(), nullptr, nullptr, TRUE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                                     nullptr, nullptr, &startup_info.StartupInfo, &process_info);
        if (!success)
            error = GetLastError();
        DeleteProcThreadAttributeList(attribute_list);
        DJ_HOST_ASSERT(success, "command spawn failed ({}): {}", static_cast<unsigned long>(error), command);
        process.reset(process_info.hProcess);
        unique_handle thread(process_info.hThread);
        running = true;

        // NOTES: cmd does not `exec` like sh does, so put the whole tree in a job to be able to kill it.
        // Best effort: if job assignment fails, fall back to terminating cmd itself
        job.reset(CreateJobObjectA(nullptr, nullptr));
        if (job.valid() && !AssignProcessToJobObject(job.get(), process.get()))
            job.reset();
        DJ_HOST_ASSERT(ResumeThread(thread.get()) != static_cast<DWORD>(-1), "command resume failed");
        write_pipe.reset();
        child_stdin.reset();

        const auto deadline = make_deadline(timeout);
        std::array<char, 4096> buffer;
        DWORD status = 0;
        bool eof = false;
        while (!eof || running) {
            if (std::chrono::steady_clock::now() >= deadline)
                DJ_PANIC("command timed out after {} ms:\n{}\n{}", timeout.count(), command, output);
            if (!eof) {
                // NOTES: anonymous pipes have no non-blocking mode, so peek before reading
                DWORD available = 0;
                if (PeekNamedPipe(read_pipe.get(), nullptr, 0, nullptr, &available, nullptr)) {
                    if (available > 0) {
                        const auto size = static_cast<DWORD>(buffer.size());
                        DWORD count = 0;
                        if (ReadFile(read_pipe.get(), buffer.data(), available < size ? available : size, &count, nullptr) &&
                            count > 0) {
                            output.append(buffer.data(), static_cast<size_t>(count));
                            continue;
                        }
                        DJ_HOST_ASSERT(GetLastError() == ERROR_BROKEN_PIPE, "command read failed");
                        eof = true;
                    }
                } else {
                    DJ_HOST_ASSERT(GetLastError() == ERROR_BROKEN_PIPE, "command read failed");
                    eof = true;
                }
            }
            if (running) {
                const auto waited = WaitForSingleObject(process.get(), 0);
                DJ_HOST_ASSERT(waited != WAIT_FAILED, "command wait failed");
                if (waited == WAIT_OBJECT_0) {
                    DJ_HOST_ASSERT(GetExitCodeProcess(process.get(), &status) != 0, "command wait failed");
                    running = false;
                }
            }
            if (eof && !running) break;
            // NOTES: anonymous pipes cannot be waited on, so this replaces `poll(..., 10)`:
            // sleep up to 10 ms, waking early if the child exits
            if (running) WaitForSingleObject(process.get(), 10);
            else Sleep(10);
        }
        return static_cast<int>(status);
    } catch (...) {
        if (job.valid())
            TerminateJobObject(job.get(), 1);
        else if (running)
            TerminateProcess(process.get(), 1);
        throw;
    }
}

#else

inline int run_process(std::string& command, const std::chrono::milliseconds timeout, std::string& output) {
    int fd[2];
    DJ_HOST_ASSERT(pipe2(fd, O_CLOEXEC) == 0, "command pipe failed");
    pid_t pid = -1;
    try {
        DJ_HOST_ASSERT(fcntl(fd[0], F_SETFL, O_NONBLOCK) == 0, "nonblocking pipe failed");
        posix_spawn_file_actions_t actions;
        DJ_HOST_ASSERT(posix_spawn_file_actions_init(&actions) == 0);
        int error = posix_spawn_file_actions_adddup2(&actions, fd[1], STDOUT_FILENO);
        if (error == 0) error = posix_spawn_file_actions_adddup2(&actions, fd[1], STDERR_FILENO);
        if (error == 0) error = posix_spawn_file_actions_addclose(&actions, fd[0]);
        if (error == 0) error = posix_spawn_file_actions_addclose(&actions, fd[1]);
        char shell[] = "sh", option[] = "-c";
        char* args[] = {shell, option, command.data(), nullptr};
        pid_t child;
        if (error == 0) error = posix_spawn(&child, "/bin/sh", &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        DJ_HOST_ASSERT(error == 0, "command spawn failed ({}): {}", error, command);
        pid = child;
        close(fd[1]);
        fd[1] = -1;

        const auto deadline = make_deadline(timeout);
        std::array<char, 4096> buffer;
        int status = 0;
        bool eof = false;
        while (!eof || pid > 0) {
            if (std::chrono::steady_clock::now() >= deadline)
                DJ_PANIC("command timed out after {} ms:\n{}\n{}", timeout.count(), command, output);
            if (!eof) {
                const auto count = ::read(fd[0], buffer.data(), buffer.size());
                if (count > 0) { output.append(buffer.data(), static_cast<size_t>(count)); continue; }
                if (count == 0) eof = true;
                else DJ_HOST_ASSERT(errno == EAGAIN || errno == EINTR, "command read failed");
            }
            if (pid > 0) {
                const auto reaped = waitpid(pid, &status, WNOHANG);
                DJ_HOST_ASSERT(reaped >= 0 || errno == EINTR, "command wait failed");
                if (reaped > 0) pid = -1;
            }
            if (eof && pid < 0) break;
            pollfd polling{eof ? -1 : fd[0], POLLIN, 0};
            DJ_HOST_ASSERT(poll(&polling, 1, 10) >= 0 || errno == EINTR, "command poll failed");
        }
        close(fd[0]);
        return status;
    } catch (...) {
        for (int f : fd) if (f >= 0) close(f);
        if (pid > 0) kill(pid, SIGKILL);
        throw;
    }
}

#endif

}  // namespace detail

inline std::string call_external_command(std::string command, bool print_command = false,
                                         std::chrono::milliseconds timeout = std::chrono::minutes(5)) {
    DJ_HOST_ASSERT(!command.empty(), "command must not be empty");
    DJ_HOST_ASSERT(timeout.count() >= 0, "command timeout must not be negative");
    if (print_command) std::printf("Running command: %s\n", command.c_str());

    std::string output;
    const auto status = detail::run_process(command, timeout, output);
    const auto exit_code = detail::to_exit_code(status);
    DJ_HOST_ASSERT(exit_code == 0, "command failed with exit code {}:\n{}\n{}", exit_code, command, output);
    return output;
}

}  // namespace deep_jit
