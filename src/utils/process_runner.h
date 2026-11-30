#pragma once

// Bounded shell execution for the `execute` tool (SEC-01/SEC-02).
//
// Replaces the previous `std::system("cd <cwd> && ( cmd ) > ... ")` flow,
// which gave the command the server's full permissions with no timeout, no
// resource limits, and no output caps, and misread the wait status
// (WEXITSTATUS without WIFEXITED).
//
// What this module guarantees, enforced in the forked child before exec:
//   - the command's working directory is the repository root (chdir);
//   - RLIMIT_NOFILE is always applied; RLIMIT_AS / RLIMIT_CPU / RLIMIT_FSIZE
//     only when configured (RLIMIT_AS misleads legitimate heavy builds, so it
//     stays opt-in);
//   - a wall-clock timeout: on expiry the whole process group is SIGKILLed,
//     so a hung command cannot outlive the request and leaves no orphans;
//   - stdout/stderr are captured to private mkstemp files and clamped to a
//     byte cap, with the full size reported (`*_bytes_total`) and a
//     `*_truncated` flag — a runaway producer cannot blow up the MCP envelope;
//   - the wait status is classified honestly: exited / signaled (with the
//     signal) / timed out / spawn failure (the child's exec errno is handed
//     back through a CLOEXEC pipe, so a failed exec is reported, not inferred).
//
// What it deliberately does NOT provide: filesystem or network isolation.
// The command runs with the privileges of the process hosting AI-Tools
// (SEC-01: `execute` is not a sandbox; it is a BOUNDED execution).
//
// POSIX-only (Linux/macOS, the project's supported platforms).

#include <string>

namespace process_runner {

struct Options {
    std::string cwd;                    // child chdir target; empty = inherit
    int timeout_ms = 120000;            // wall-clock bound; 0 disables the watchdog
    long long max_output_bytes = 262144; // per-stream cap; 0 disables the cap

    // Resource limits applied in the child before exec. 0 = limit unset.
    long long memory_mb = 0;            // RLIMIT_AS (opt-in: may break heavy builds)
    int cpu_seconds = 0;                // RLIMIT_CPU
    long long max_file_mb = 0;          // RLIMIT_FSIZE
    int max_open_files = 4096;          // RLIMIT_NOFILE (hardened by default)
};

struct Report {
    // Exactly one of these kinds is set:
    //   "exited"       — normal termination; exit_code valid
    //   "signaled"     — killed by a signal; signal_no/signal_name valid
    //   "timed_out"    — watchdog expired; the process group was SIGKILLed
    //   "spawn_failed" — fork/exec failed; errno + errno_message valid
    std::string termination;
    int exit_code = -1;      // valid only for "exited"
    int signal_no = 0;       // valid only for "signaled"
    std::string signal_name; // valid for "signaled" and for "timed_out" (SIGKILL)
    std::string hint;        // operational guidance for timed_out / spawn_failed

    int errno_value = 0;         // valid only for "spawn_failed"
    std::string errno_message;   // valid only for "spawn_failed"

    std::string stdout_text;
    std::string stderr_text;
    long long stdout_bytes_total = 0;
    long long stderr_bytes_total = 0;
    bool stdout_truncated = false;
    bool stderr_truncated = false;

    long long duration_ms = 0;
};

// Run `command` through /bin/sh -c with the bounds in `options`.
// NEVER fails to return: every failure mode (fork, exec, timeout, signal)
// arrives as a classified Report, so the tool layer always has an honest
// termination kind for its MCP envelope (SEC-02).
Report run_shell(const std::string& command, const Options& options);

// Deterministic test seam (same role as KnowledgeStore::set_sql_fault for
// DB-01): override the shell binary so a spawn failure can be reproduced
// without depending on machine state. Empty string (default) = /bin/sh.
void set_shell_path_for_tests(const std::string& shell_path);

} // namespace process_runner
