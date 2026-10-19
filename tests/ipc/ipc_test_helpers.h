#pragma once

// Stage 9 test/bench helpers: portable child-process spawning (POSIX
// fork()+execv(); Windows CreateProcess) with a hard kill timeout, stdout
// capture to a temp file, and a key=value output parser.
//
// Never a bare fork(): the child immediately execs a separate binary
// (ipc_reader_helper). The child's stdout/stderr go to a temp file rather than
// a pipe so a chatty or hung child can never block the parent; the parent
// reads the file after the child exits (or polls it for a marker line).
//
// Every ChildProcess is killed on destruction if still running, and wait()
// kills after its timeout (default 5 s), so a failed
// handshake fails the test instead of hanging it.

#include "ipc/book_snapshot_shm.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace mde::ipc::testing {

inline constexpr std::chrono::milliseconds kChildTimeout{5000};

struct WaitResult {
    bool timed_out = false; // killed because the timeout expired
    bool exited = false;
    int exit_code = -1; // POSIX killed-by-signal: 128 + signal; Windows TerminateProcess: 137
};

class ChildProcess {
public:
    ChildProcess() = default;
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;
    ChildProcess(ChildProcess&& o) noexcept { *this = std::move(o); }
    ChildProcess& operator=(ChildProcess&& o) noexcept {
        if (this != &o) {
            cleanup();
            started_ = o.started_;
            reaped_ = o.reaped_;
            result_ = o.result_;
            out_path_ = std::move(o.out_path_);
#if defined(_WIN32)
            handle_ = o.handle_;
            o.handle_ = nullptr;
#else
            pid_ = o.pid_;
            o.pid_ = -1;
#endif
            o.started_ = false;
        }
        return *this;
    }
    ~ChildProcess() { cleanup(); }

    // Starts `exe` with `args`; stdout+stderr go to `out_path` (truncated).
    static ChildProcess spawn(const std::string& exe, const std::vector<std::string>& args, const std::string& out_path) {
        ChildProcess c;
        c.out_path_ = out_path;
#if defined(_WIN32)
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE out = CreateFileA(out_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (out == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("spawn: cannot open output file " + out_path);
        }
        std::string cmd = "\"" + exe + "\"";
        for (const auto& a : args) {
            cmd += " " + a; // args are simple tokens (no spaces/quotes) by construction
        }
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = out;
        si.hStdError = out;
        PROCESS_INFORMATION pi{};
        std::vector<char> buf(cmd.begin(), cmd.end());
        buf.push_back('\0');
        const BOOL ok = CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(out);
        if (!ok) {
            throw std::runtime_error("spawn: CreateProcess failed, error " + std::to_string(GetLastError()));
        }
        CloseHandle(pi.hThread);
        c.handle_ = pi.hProcess;
#else
        // Everything the child needs is prepared BEFORE fork (the child may
        // only use async-signal-safe calls until exec).
        std::vector<std::string> argv_s;
        argv_s.push_back(exe);
        argv_s.insert(argv_s.end(), args.begin(), args.end());
        std::vector<char*> argv;
        for (auto& s : argv_s) {
            argv.push_back(s.data());
        }
        argv.push_back(nullptr);
        const int fd = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) {
            throw std::runtime_error("spawn: cannot open output file " + out_path);
        }
        const pid_t pid = ::fork();
        if (pid < 0) {
            ::close(fd);
            throw std::runtime_error("spawn: fork failed");
        }
        if (pid == 0) {
            ::dup2(fd, 1);
            ::dup2(fd, 2);
            ::close(fd);
            ::execv(argv[0], argv.data());
            ::_exit(127); // exec failed
        }
        ::close(fd);
        c.pid_ = pid;
#endif
        c.started_ = true;
        return c;
    }

    bool running() {
        if (!started_ || reaped_) {
            return false;
        }
        return !poll_exit();
    }

    // Waits up to `timeout`; if the child is still alive, kills it and reports timed_out.
    WaitResult wait(std::chrono::milliseconds timeout = kChildTimeout) {
        if (!started_) {
            return {};
        }
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!reaped_ && !poll_exit()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                kill();
                result_.timed_out = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return result_;
    }

    // SIGKILL / TerminateProcess, then reap.
    void kill() {
        if (!started_ || reaped_) {
            return;
        }
#if defined(_WIN32)
        TerminateProcess(handle_, 137);
        WaitForSingleObject(handle_, 5000);
        poll_exit();
#else
        ::kill(pid_, SIGKILL);
        int status = 0;
        ::waitpid(pid_, &status, 0);
        record_status(status);
#endif
    }

    // Polls the output file (the child's stdout) until it contains `marker`
    // or `timeout` passes. Used for the child -> parent "I'm attached" signal.
    bool wait_for_output(const std::string& marker, std::chrono::milliseconds timeout = kChildTimeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline) {
            if (read_output().find(marker) != std::string::npos) {
                return true;
            }
            if (!running()) {
                return read_output().find(marker) != std::string::npos;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }

    std::string read_output() const {
        std::ifstream f(out_path_, std::ios::binary);
        std::ostringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

private:
    // Non-blocking: true (and result_ filled) if the child has exited.
    bool poll_exit() {
#if defined(_WIN32)
        if (WaitForSingleObject(handle_, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(handle_, &code);
            result_.exited = true;
            result_.exit_code = static_cast<int>(code);
            reaped_ = true;
            return true;
        }
        return false;
#else
        int status = 0;
        const pid_t r = ::waitpid(pid_, &status, WNOHANG);
        if (r == pid_) {
            record_status(status);
            return true;
        }
        return false;
#endif
    }
#if !defined(_WIN32)
    void record_status(int status) {
        result_.exited = true;
        result_.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
        reaped_ = true;
    }
#endif
    void cleanup() noexcept {
        if (started_) {
            try {
                kill();
            } catch (...) {
            }
#if defined(_WIN32)
            if (handle_ != nullptr) {
                CloseHandle(handle_);
                handle_ = nullptr;
            }
#endif
            started_ = false;
        }
        if (!out_path_.empty()) {
            std::error_code ec;
            std::filesystem::remove(out_path_, ec);
            out_path_.clear();
        }
    }

    bool started_ = false;
    bool reaped_ = false;
    WaitResult result_{};
    std::string out_path_;
#if defined(_WIN32)
    HANDLE handle_ = nullptr;
#else
    pid_t pid_ = -1;
#endif
};

// "key=value" lines -> map (later keys win). Lines without '=' are ignored.
inline std::map<std::string, std::string> parse_kv(const std::string& text) {
    std::map<std::string, std::string> m;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto eq = line.find('=');
        if (eq != std::string::npos && eq > 0) {
            m[line.substr(0, eq)] = line.substr(eq + 1);
        }
    }
    return m;
}

inline uint64_t kv_u64(const std::map<std::string, std::string>& m, const std::string& key) {
    const auto it = m.find(key);
    if (it == m.end()) {
        throw std::runtime_error("missing key in child output: " + key);
    }
    return std::stoull(it->second);
}

// Unique temp file path for a child's captured output.
inline std::string temp_output_path(const std::string& tag) {
    static unsigned counter = 0;
    return (std::filesystem::temp_directory_path() / ("mde_ipc_" + tag + "_" + std::to_string(++counter) + "_" +
                                                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() & 0xFFFFFF) + ".out"))
        .string();
}

// Deterministic, self-describing snapshot for sequence `seq`: every field is a
// pure function of (locate, seq), so a reader can verify a snapshot it has
// never seen before. magic/version/ts/checksum are filled by publish_snapshot.
inline BookSnapshot make_test_snapshot(uint16_t locate, uint64_t seq, uint32_t version = kSnapshotVersion) {
    BookSnapshot s{};
    s.magic = kSnapshotMagic;
    s.schema_version = version;
    s.stock_locate = locate;
    s.sequence_number = seq;
    s.best_bid_raw = 1000000u + static_cast<uint32_t>(seq % 1000) * 100u;
    s.best_ask_raw = s.best_bid_raw + 100u;
    s.bid_qty_at_best = 100u + static_cast<uint32_t>(seq % 500);
    s.ask_qty_at_best = 200u + static_cast<uint32_t>(seq % 700);
    s.bid_depth_count = kMaxDepthLevels;
    s.ask_depth_count = kMaxDepthLevels;
    for (size_t i = 0; i < kMaxDepthLevels; ++i) {
        s.bid_levels[i] = {s.best_bid_raw - static_cast<uint32_t>(i) * 100u, s.bid_qty_at_best + static_cast<uint32_t>(i)};
        s.ask_levels[i] = {s.best_ask_raw + static_cast<uint32_t>(i) * 100u, s.ask_qty_at_best + static_cast<uint32_t>(i)};
    }
    return s;
}

// True iff `s` is exactly make_test_snapshot(s.stock_locate, s.sequence_number)
// apart from the writer-stamped timestamp/checksum fields.
inline bool is_consistent_test_snapshot(const BookSnapshot& s) {
    BookSnapshot e = make_test_snapshot(s.stock_locate, s.sequence_number, s.schema_version);
    e.writer_timestamp_ns = s.writer_timestamp_ns;
    e.writer_timestamp_ns_copy = s.writer_timestamp_ns_copy;
    e.checksum = s.checksum;
    return std::memcmp(&e, &s, sizeof(s)) == 0;
}

// Spawns ipc_reader_helper (path from MDE_IPC_HELPER_PATH, set by CMake).
inline ChildProcess spawn_helper(const std::string& helper_exe, const std::vector<std::string>& args) {
    return ChildProcess::spawn(helper_exe, args, temp_output_path("child"));
}

} // namespace mde::ipc::testing
