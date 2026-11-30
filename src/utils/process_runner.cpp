// Bounded shell execution (SEC-01/SEC-02). See process_runner.h for the
// guarantees and the deliberate limits of this mechanism.

#include "utils/process_runner.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace process_runner {

namespace {

// Test seam: overrides the shell binary (see set_shell_path_for_tests).
std::string g_shell_path;

const char* signal_name_of(int sig) {
    switch (sig) {
        case SIGHUP:  return "SIGHUP";
        case SIGINT:  return "SIGINT";
        case SIGQUIT: return "SIGQUIT";
        case SIGABRT: return "SIGABRT";
        case SIGKILL: return "SIGKILL";
        case SIGTERM: return "SIGTERM";
        case SIGPIPE: return "SIGPIPE";
        case SIGFPE:  return "SIGFPE";
        case SIGBUS:  return "SIGBUS";
        case SIGSEGV: return "SIGSEGV";
        case SIGXFSZ: return "SIGXFSZ";
        case SIGUSR1: return "SIGUSR1";
        case SIGUSR2: return "SIGUSR2";
        default:      return nullptr; // caller synthesizes "SIG<no>"
    }
}

// Create an unlinked capture file: mkstemp gives us a private, unpredictable
// fd (mode 0600, no /tmp symlink race) and unlinking it immediately keeps the
// capture invisible to the command itself and to other processes. All access
// afterwards goes through the fd.
bool make_capture(int& fd, std::string& errno_message) {
    std::string tmpl = "/tmp/ai-tools-out-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    fd = mkstemp(buf.data());
    if (fd < 0) {
        errno_message = std::strerror(errno);
        return false;
    }
    unlink(buf.data()); // fd stays usable; the name is gone
    return true;
}

// Read at most `cap` bytes from the fd (0 = uncapped), reporting the true
// file size — the cap protects the MCP envelope, never the truth.
void read_capture(int fd, long long cap, std::string& text, long long& total, bool& truncated) {
    total = 0;
    struct stat st {};
    if (fstat(fd, &st) == 0) total = static_cast<long long>(st.st_size);

    truncated = (cap > 0 && total > cap);
    const long long to_read = truncated ? cap : total;

    if (lseek(fd, 0, SEEK_SET) == -1) return;
    text.resize(static_cast<size_t>(to_read));
    long long got = 0;
    while (got < to_read) {
        ssize_t n = read(fd, text.data() + got, static_cast<size_t>(to_read - got));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break; // short read: keep what we have
        got += n;
    }
    text.resize(static_cast<size_t>(got));
}

// Apply a resource limit as min(configured, existing hard limit) so an
// unprivileged server can only tighten, never relax, what the OS already allows.
void apply_limit(int resource, rlim_t value) {
    if (value == 0) return;
    struct rlimit rl {};
    if (getrlimit(resource, &rl) != 0) return;
    rl.rlim_cur = std::min(rl.rlim_max, value);
    setrlimit(resource, &rl);
}

// Everything the child runs between fork and exec — or between the failed
// exec and _exit. Never returns unless exec succeeded.
void child_setup(const std::string& command, const Options& options, int handshake_write,
                 int out_fd, int err_fd) {
    // Own process group: a timeout kill reaches every descendant via kill(-pgid).
    setpgid(0, 0);

    if (!options.cwd.empty() && chdir(options.cwd.c_str()) != 0) {
        int e = errno;
        ssize_t ignored = write(handshake_write, &e, sizeof(e));
        (void)ignored;
        _exit(127);
    }

    apply_limit(RLIMIT_AS, options.memory_mb > 0 ? static_cast<rlim_t>(options.memory_mb) * 1048576
                                                 : static_cast<rlim_t>(0));
    apply_limit(RLIMIT_CPU, options.cpu_seconds > 0 ? static_cast<rlim_t>(options.cpu_seconds)
                                                    : static_cast<rlim_t>(0));
    apply_limit(RLIMIT_FSIZE, options.max_file_mb > 0 ? static_cast<rlim_t>(options.max_file_mb) * 1048576
                                                      : static_cast<rlim_t>(0));
    apply_limit(RLIMIT_NOFILE, options.max_open_files > 0 ? static_cast<rlim_t>(options.max_open_files)
                                                          : static_cast<rlim_t>(0));

    // stdin from /dev/null: a command can never block the tool layer waiting
    // on interactive input. stdout/stderr into the capture fds.
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        close(devnull);
    }
    dup2(out_fd, STDOUT_FILENO);
    dup2(err_fd, STDERR_FILENO);

    // Do NOT close the fds here: all three are FD_CLOEXEC, so a successful
    // exec closes them implicitly (that implicit close of the handshake write
    // end IS the parent's success signal), and on a failed exec the handshake
    // fd must stay open to deliver the errno below. dup2 cleared CLOEXEC on
    // the new 0/1/2 copies, which is what the started command uses.
    const std::string shell = g_shell_path.empty() ? std::string("/bin/sh") : g_shell_path;
    std::vector<std::string> args = {shell, "-c", command};
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);

    execv(shell.c_str(), argv.data());

    // Only reached when exec failed: hand the errno to the parent before dying
    // (SEC-02: a spawn failure is reported, not inferred from an exit code).
    int e = errno;
    ssize_t ignored = write(handshake_write, &e, sizeof(e));
    (void)ignored;
    _exit(127);
}

} // namespace

void set_shell_path_for_tests(const std::string& shell_path) {
    g_shell_path = shell_path;
}

Report run_shell(const std::string& command, const Options& options) {
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    Report report;

    std::string setup_error;
    int out_fd = -1, err_fd = -1;
    if (!make_capture(out_fd, setup_error) || !make_capture(err_fd, setup_error)) {
        if (out_fd >= 0) close(out_fd);
        if (err_fd >= 0) close(err_fd);
        report.termination = "spawn_failed";
        report.errno_value = errno;
        report.errno_message = "could not create capture files: " + setup_error;
        report.hint = "Execution could not even start (capture setup failed); retry the command.";
        report.duration_ms = static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count());
        return report;
    }

    // Handshake pipe: the child's CLOEXEC write end is closed by a successful
    // exec (parent sees EOF => the command really started); a failed exec or
    // chdir writes its errno instead (parent reads an int => spawn_failed).
    int handshake[2] = {-1, -1};
    if (pipe(handshake) != 0) {
        close(out_fd);
        close(err_fd);
        report.termination = "spawn_failed";
        report.errno_value = errno;
        report.errno_message = std::string("pipe failed: ") + std::strerror(errno);
        report.hint = "Execution could not even start (pipe setup failed); retry the command.";
        return report;
    }
    fcntl(handshake[1], F_SETFD, FD_CLOEXEC); // closing at exec is the success signal
    fcntl(out_fd, F_SETFD, FD_CLOEXEC);      // dup2 clears this for the child's 1/2
    fcntl(err_fd, F_SETFD, FD_CLOEXEC);

    pid_t child = fork();
    if (child < 0) {
        int e = errno;
        close(out_fd);
        close(err_fd);
        close(handshake[0]);
        close(handshake[1]);
        report.termination = "spawn_failed";
        report.errno_value = e;
        report.errno_message = std::string("fork failed: ") + std::strerror(e);
        report.hint = "Execution could not even start (fork failed); retry the command.";
        return report;
    }

    if (child == 0) {
        child_setup(command, options, handshake[1], out_fd, err_fd);
        // child_setup never returns; fallback:
        _exit(127);
    }

    // Parent side. Close the handshake write end: only the child's CLOEXEC
    // copy remains, so the read below resolves exactly at the exec boundary.
    // The capture fds stay open here — the child works through its dup2 copies.
    close(handshake[1]);

    // Did exec succeed? errno bytes => spawn failure; EOF => the command runs.
    int spawn_errno = 0;
    bool spawn_failed = false;
    for (;;) {
        ssize_t n = read(handshake[0], &spawn_errno, sizeof(spawn_errno));
        if (n == static_cast<ssize_t>(sizeof(spawn_errno))) { spawn_failed = true; break; }
        if (n == 0) break; // EOF: exec succeeded
        if (n < 0) {
            if (errno == EINTR) continue;
            break; // cannot classify the handshake; fall through and reap
        }
        break; // partial read: treat as failure
    }
    close(handshake[0]);

    if (spawn_failed) {
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        report.termination = "spawn_failed";
        report.errno_value = spawn_errno;
        report.errno_message = std::strerror(spawn_errno);
        report.hint = "The command process could not be started (exec failed); "
                      "check the shell, the working directory, and for resource exhaustion.";
        read_capture(out_fd, options.max_output_bytes, report.stdout_text,
                     report.stdout_bytes_total, report.stdout_truncated);
        read_capture(err_fd, options.max_output_bytes, report.stderr_text,
                     report.stderr_bytes_total, report.stderr_truncated);
        close(out_fd);
        close(err_fd);
        report.duration_ms = static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count());
        return report;
    }

    int status = 0;
    bool reaped = false;
    bool timed_out = false;
    bool wait_failed = false; // waitpid itself errored: nothing was observed

    if (options.timeout_ms <= 0) {
        pid_t r = 0;
        do {
            r = waitpid(child, &status, 0);
        } while (r < 0 && errno == EINTR);
        reaped = (r == child);
        wait_failed = (r < 0 && r != 0);
    } else {
        const auto deadline = start + std::chrono::milliseconds(options.timeout_ms);
        while (!reaped && !wait_failed && clock::now() < deadline) {
            pid_t r = waitpid(child, &status, WNOHANG);
            if (r == child) { reaped = true; break; }
            if (r < 0) {
                if (errno == EINTR) continue;
                wait_failed = true; // ECHILD etc.: nothing left to wait for
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reaped && !wait_failed) {
            timed_out = true;
            kill(-child, SIGKILL); // the whole process group: no orphans outlive the timeout
            kill(child, SIGKILL);  // belt: re-joiners that left the group
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
        }
    }

    if (wait_failed && !reaped) {
        // Nothing could be observed: report that honestly instead of guessing
        // an exit status from an uninitialized `status` (SEC-02).
        report.termination = "spawn_failed";
        report.errno_value = errno;
        report.errno_message = std::string("could not wait for the command process: ") +
                               std::strerror(errno);
        report.hint = "The command process could not be observed; its result is unknown. "
                      "Treat the run as not executed and re-run it.";
    } else if (timed_out) {
        report.termination = "timed_out";
        report.signal_no = SIGKILL;
        report.signal_name = "SIGKILL";
        report.hint = "The command exceeded the " + std::to_string(options.timeout_ms) +
                      " ms bound and was SIGKILLed together with its process group. "
                      "Raise the bound (AI_TOOLS_EXECUTE_TIMEOUT_MS or timeout_ms) or "
                      "split the command into shorter steps.";
    } else if (WIFSIGNALED(status)) {
        report.termination = "signaled";
        report.signal_no = WTERMSIG(status);
        const char* name = signal_name_of(report.signal_no);
        report.signal_name = name ? name : ("SIG" + std::to_string(report.signal_no));
#ifdef WCOREDUMP
        if (WCOREDUMP(status)) report.hint = "The command dumped core.";
#endif
    } else if (WIFEXITED(status)) {
        report.termination = "exited";
        report.exit_code = WEXITSTATUS(status);
    } else {
        // waitpid reported without an exited/signaled status (should not
        // happen with a valid reaped child; be honest rather than guess).
        report.termination = "spawn_failed";
        report.errno_message = "could not classify the termination of the command process";
        report.hint = "The command process ended in an unclassifiable way; re-run it.";
    }

    read_capture(out_fd, options.max_output_bytes, report.stdout_text,
                 report.stdout_bytes_total, report.stdout_truncated);
    read_capture(err_fd, options.max_output_bytes, report.stderr_text,
                 report.stderr_bytes_total, report.stderr_truncated);
    close(out_fd);
    close(err_fd);

    report.duration_ms = static_cast<long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - start).count());
    return report;
}

} // namespace process_runner
