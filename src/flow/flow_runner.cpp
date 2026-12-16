// =============================================================================
//  src/flow/flow_runner.cpp —— Flow 引擎实现
// =============================================================================
//  逐条对照 Y:\fpga-lsp\fpgalsp\flow.py::FlowRunner 实现。
//  Python 用异常表达失败（TdError）；这里改成显式的 Failure 返回值，
//  因为整个 worker 跑在独立线程里，异常逃出线程会直接 terminate 进程。
// =============================================================================

// std::getenv 在 MSVC 上是 C4996；这里读的是用户设置的环境变量，风险为零。
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS 1
#endif

#include <fstream>
#include "flow/flow_runner.h"

#include "platform/path.h"  // state_dir()（Wave 3 / W1：状态目录可外移）
#include "platform/write_service.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <re2/re2.h>

#include "flow/flow_logic.h"
#include "flow/flow_status.h"  // GUI 6 步：flow.status 统计表 + 步骤标记
#include "flow/probe.h"
#include "platform/encoding.h"
#include "platform/never_throw.h"
#include "hdl/auto_exclude.h"
#include "reports/reports_aggregate.h"
#include "td/td_device.h"
#include "td/td_output.h"
#include "td/td_session.h"
#include "td/tcl_quote.h"

#include "platform/text.h"
#include <array>
namespace fpgalsp::flow {
namespace {

namespace fs = std::filesystem;

// -----------------------------------------------------------------------------
// 小工具（全部 never-throw）
// -----------------------------------------------------------------------------

std::string Slashes(std::string text) {
    for (char& c : text) {
        if (c == '\\') c = '/';
    }
    return text;
}

using platform::Join;

bool IsFile(std::string_view path) {
    if (path.empty()) return false;
    std::error_code ec;
    return fs::is_regular_file(fs::path(std::string(path)), ec) && !ec;
}

bool IsDirectory(std::string_view path) {
    if (path.empty()) return false;
    std::error_code ec;
    return fs::is_directory(fs::path(std::string(path)), ec) && !ec;
}

bool MakeDirs(std::string_view project_dir, std::string_view path) {
    if (path.empty()) return false;
    // 统一写服务：目录创建走 root 策略（默认 flow_root/cache_root 都在 <state> 下）。
    const platform::writes::Result made = platform::writes::EnsureDir(
        project_dir, path, platform::writes::Options{.caller = "flow.make_dirs"});
    // 与旧逻辑等价：建成功或"已经是目录"都算成功（旧实现忽略 create_directories 的错误码）。
    return made.ok || IsDirectory(path);
}

std::vector<std::string> ListDir(std::string_view dir) {
    std::vector<std::string> names;
    if (dir.empty() || !IsDirectory(dir)) return names;
    std::error_code ec;
    fs::directory_iterator it(fs::path(std::string(dir)), ec);
    if (ec) return names;
    const fs::directory_iterator end;
    while (it != end) {
        const std::u8string name = it->path().filename().u8string();
        names.emplace_back(reinterpret_cast<const char*>(name.data()), name.size());
        it.increment(ec);
        if (ec) break;
    }
    std::ranges::sort(names);
    return names;
}

std::vector<std::string> ListSubdirs(std::string_view dir) {
    std::vector<std::string> names;
    if (dir.empty() || !IsDirectory(dir)) return names;
    std::error_code ec;
    fs::directory_iterator it(fs::path(std::string(dir)), ec);
    if (ec) return names;
    const fs::directory_iterator end;
    while (it != end) {
        std::error_code status_ec;
        if (fs::is_directory(it->path(), status_ec) && !status_ec) {
            const std::u8string name = it->path().filename().u8string();
            names.emplace_back(reinterpret_cast<const char*>(name.data()), name.size());
        }
        it.increment(ec);
        if (ec) break;
    }
    std::ranges::sort(names);
    return names;
}

double Mtime(std::string_view path) {
    if (path.empty()) return 0.0;
    std::error_code ec;
    const auto time = fs::last_write_time(fs::path(std::string(path)), ec);
    if (ec) return 0.0;
    const auto system_time = std::chrono::clock_cast<std::chrono::system_clock>(time);
    return std::chrono::duration<double>(system_time.time_since_epoch()).count();
}

bool WriteTextFile(std::string_view project_dir, std::string_view path,
                   std::string_view text) {
    if (path.empty()) return false;
    // 统一写服务（状态目录/run 目录策略 + 原子写 + 审计）。
    const platform::writes::Result result = platform::writes::Write(
        project_dir, path, text, platform::writes::Options{.caller = "flow.file"});
    return result.ok;
}

std::string ReadTextFile(std::string_view path) {
    const auto result = platform::try_read_file_utf8(path);
    return result.has_value() ? *result : std::string();
}

std::string BaseName(std::string_view path) {
    const std::size_t pos = path.find_last_of("/\\");
    return pos == std::string_view::npos ? std::string(path) : std::string(path.substr(pos + 1));
}

using platform::EndsWith;

// 扩展名比对要不区分大小写：TD 自己有时候写 .MDN（Windows 文件系统不区分）
bool EndsWithNoCase(std::string_view text, std::string_view suffix) {
    if (text.size() < suffix.size()) return false;
    const std::size_t offset = text.size() - suffix.size();
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        char a = text[offset + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

bool HasNonSpace(std::string_view text) {
    return std::ranges::any_of(text, [](char c) {
        return c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\f' && c != '\v';
    });
}

// -----------------------------------------------------------------------------
// 工程到底有没有配探针？
// -----------------------------------------------------------------------------
// 唯一依据是 TD 自己的约定位置 `<project>/chip_debugger/*.mdn`（probe.h 里已经
// 声明过这层约定，不要再发明一份配置）。判定用"非空"而不是"存在"：
//   * TD 会建占位的空 mdn；
//   * 普通（没配探针）工程必须继续走"不强制 watcher"的老路径 —— 这是回归红线。
bool HasProbeMdn(const project::Project& project) {
    const std::string dir = probe::ChipDebuggerDir(project);
    return std::ranges::any_of(ListDir(dir), [&dir](const std::string& name) {
        if (!EndsWithNoCase(name, ".mdn")) return false;
        const std::string path = Join(dir, name);
        if (!IsFile(path)) return false;
        return HasNonSpace(ReadTextFile(path));
    });
}

double Round1(double value) { return std::nearbyint(value * 10.0) / 10.0; }

std::string Hex8(unsigned long long value) {
    return std::format("{:08x}", value);
}

// 只读文件尾部 n 字节（不读全文）。
//
// 为什么需要它：心跳线程每 1.5 s 都要看 run.log 的尾部来判断进度/告警，
// 而原实现是 ReadTextFile(全文) -> NormaliseNewlines(再整份拷) -> 才截最后 20000
// 字符。一次 phy 流程 300+ 次 tick，每次都在 MB 级日志上做全量读写，
// 与 worker 线程抢同一块缓存和分配器。
//
// 按字节截断是安全的：这段文本只用于正则匹配与进度检测，不参与 UTF-8 校验，
// 也不直接展示给用户。
std::string ReadTextFileTail(const std::string& path, std::size_t max_bytes) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) return std::string();
    in.seekg(0, std::ios::end);
    const auto size = static_cast<std::size_t>(in.tellg());
    const std::size_t want = size > max_bytes ? max_bytes : size;
    const std::size_t from = size - want;
    in.seekg(static_cast<std::streamoff>(from), std::ios::beg);
    std::string out;
    out.resize(want);
    in.read(out.data(), static_cast<std::streamsize>(want));
    out.resize(static_cast<std::size_t>(in.gcount()));
    return out;
}
std::string NormaliseNewlines(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c == '\r') c = '\n';
    }
    return out;
}

// 对应 Python 的 run.log 报错行提取（heartbeat 与 failure_detail 共用）
std::string RunLogErrorTail(std::string_view run_log_path) {
    const std::string text = ReadTextFile(run_log_path);
    if (text.empty()) return {};
    static const RE2 kWarningRe(R"(\b(?:ERROR|CRITICAL-WARNING|WARNING)\b)");
    const std::string normalised = NormaliseNewlines(text);
    std::vector<std::string> hits;
    std::size_t start = 0;
    while (start <= normalised.size()) {
        const std::size_t pos = normalised.find('\n', start);
        const std::string line = pos == std::string::npos
                                     ? normalised.substr(start)
                                     : normalised.substr(start, pos - start);
        std::string_view trimmed(line);
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.remove_prefix(1);
        }
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
            trimmed.remove_suffix(1);
        }
        if (!trimmed.empty() && trimmed.front() != '=' &&
            RE2::PartialMatch(trimmed, kWarningRe)) {
            hits.emplace_back(trimmed);
        }
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    if (hits.empty()) return {};
    const std::size_t from = hits.size() > 3 ? hits.size() - 3 : 0;
    std::string out;
    for (std::size_t i = from; i < hits.size(); ++i) {
        if (!out.empty()) out += " / ";
        out += hits[i];
    }
    return out;
}

// -----------------------------------------------------------------------------
// 真实 TD 会话
// -----------------------------------------------------------------------------

class TdFlowSession final : public FlowSession {
public:
    // cwd = `.al` 所在目录：与 TD GUI 完全一致（GUI 的会话 cwd 就是工程目录，
    // 所以它把 `<prj>_Runs/`、`log/`、`chip_debugger/` 都写在 .al 同级）。
    // 这也让 `.al` 里的相对路径（`al_ip/xxx.v`）能正常解析。
    TdFlowSession(const td::TdChoice& td, const std::string& work_dir) {
        td::TdSessionOptions options;
        options.work_dir = work_dir;
        // TD 的会话日志写在 cwd（= .al 目录）里；GUI 自己把它们放进 <al>/log/，
        // 这里会话结束时做同样的归位，工程根目录保持干净。
        options.log_dir = work_dir + "/log";
        session_ = std::make_unique<td::TdSession>(td, options);  // 启动失败抛 TdError
    }

    std::string Run(std::string_view tcl, double timeout_seconds) override {
        if (!session_) return {};
        try {
            return session_->Run(tcl, timeout_seconds);
        } catch (const std::exception& exc) {
            // 超时 / 管道断开：记录原因，会话标记为不可用（不把异常抛给 flow 线程）
            last_error_ = exc.what();
            dead_ = true;
            return {};
        }
    }

    void Kill() override {
        if (!session_) return;
        // ⚠ 只杀一次：Cancel（调用线程）与 heartbeat（看门狗线程）都可能调到这里，
        //   TdSession::Kill() 会 CloseHandle(job)，并发调用会重复关同一个 handle。
        bool expected = false;
        if (!killed_.compare_exchange_strong(expected, true)) return;
        try {
            session_->Kill();  // Job Object 终止整棵进程树 -> 不留孤儿
        } catch (...) {
        }
        dead_ = true;
    }

    void Close() override {
        if (!session_) return;
        // ⚠ 不要显式调 session_->Close()：TdSession 的析构函数**自己会** Close()，
        //   显式调一次 + 析构再调一次会让 impl_->Cleanup() 跑两遍（重复关句柄）。
        //   这里只放掉所有权，让析构走唯一的那一次 Close。
        std::unique_ptr<td::TdSession> dying = std::move(session_);
        try {
            dying.reset();
        } catch (...) {
            // 析构里抛异常会 terminate，这里兜不住；至少不让它影响调用方
        }
    }

    std::string LastError() const override { return last_error_; }
    bool Dead() const { return dead_; }

private:
    std::unique_ptr<td::TdSession> session_;
    std::string last_error_;
    std::atomic<bool> killed_{false};
    bool dead_ = false;
};

// 一次步骤的失败（对应 Python 里抛出的 TdError）
struct Failure {
    bool failed = false;
    std::string reason;
};

Failure Fail(std::string reason) { return Failure{.failed=true, .reason=std::move(reason)}; }
Failure Ok() { return Failure{}; }

}  // namespace

// -----------------------------------------------------------------------------
// 环境 / 默认目录
// -----------------------------------------------------------------------------

double StallSecondsFromEnv(double fallback) {
    const char* raw = std::getenv("FPGALSP_FLOW_STALL_SECONDS");
    if (raw == nullptr || *raw == '\0') return fallback;
    char* end = nullptr;
    const double seconds = std::strtod(raw, &end);
    if (end == raw || !std::isfinite(seconds) || seconds <= 0.0) return fallback;
    return seconds;
}

std::string DefaultFlowRoot(const project::Project& project) {
    return Join(platform::state_dir(project.dir), "flow");
}

std::string DefaultCacheRoot(const project::Project& project) {
    return Join(platform::state_dir(project.dir), "cache");
}

// -----------------------------------------------------------------------------
// FlowState
// -----------------------------------------------------------------------------

jsonrpc::Json FlowState::ToJson() const {
    jsonrpc::Json out = jsonrpc::Json::object();
    out["running"] = running;
    out["stage"] = stage;
    out["stages"] = stages;
    out["runId"] = run_id;
    out["startedAt"] = started_at;
    out["elapsed"] = elapsed;
    out["lastMessage"] = last_message;
    if (ok.has_value()) {
        out["ok"] = *ok;
    } else {
        out["ok"] = nullptr;
    }
    out["error"] = error;
    out["log"] = log;
    out["jobs"] = jobs;
    // GUI 的 6 个步骤（含每步耗时）：见 FlowRunner::Status() 里的收集逻辑。
    // 只**追加**这一个键，现有字段（state/stage/elapsed/running/lines/...）不动。
    out["steps"] = steps;
    return out;
}

// -----------------------------------------------------------------------------
// Impl
// -----------------------------------------------------------------------------

struct FlowRunner::Impl {
    FlowRunner* owner = nullptr;

    FlowRunner::NotifyFn notify;
    FlowRunner::LogFn log;

    mutable std::mutex mutex;
    FlowState state;

    // Start 本身也要串行：否则两个线程可能同时看到 running=false 并各起一条 worker
    std::mutex start_mutex;
    std::thread thread;
    std::atomic<bool> cancel{false};
    std::atomic<double> cancel_at{0.0};

    std::mutex session_mutex;
    std::unique_ptr<FlowSession> session;

    // P0-3：run_name -> 是否成功设置 tcl_beforestep 钩子。
    // key 存在 = 已经尝试过（成功或判定不支持），避免每次 RunStage 重复发 set_param。
    std::mutex hook_mutex;
    std::map<std::string, bool> probe_hook_state;
    // 挂钩子前 `get_param` 读到的原值（key = "run step keyword"）。
    // 流程结束必须原样写回：set_param 会写进 .al 的 run 配置，留着会打乱用户在
    // TD GUI 里的正常操作（用户实测：不 reset runs 就看不到 mark_debug 的网）。
    std::map<std::string, std::string> saved_hook_values;
    // 本次 run 交给 TD 的 gate 配置（`insert_debugger -cwc`）。phy 成功后要用它写 sidecar：
    // 保留总线/触发/时钟（Chipwatcher code 才跟位流一致），只换 <logic_eram> 的几何。
    std::string gate_cwc_path;

    std::string run_dir;
    std::string stage_run;
    double stage_started = 0.0;
    std::string stall_reason;
    std::atomic<bool> heartbeat_stop{false};
    // 每次 Start 递增。心跳线程只服务"它自己那一次 run"：Start 会在 join 上一个 worker
    // **之前**重置 state（running=true / stage=starting），旧心跳若只看 state.running，
    // 就会被新 run 的状态"复活"，永远不退出 —— 于是 join 等心跳、心跳等状态，死锁。
    // 实测：同一 MCP 会话第二次 fpga_flow_run_step 永久挂起（2026-11-22）。
    std::atomic<std::uint64_t> heartbeat_generation{0};

    // TD 报告过但可能不存在的 run.log（对应 Python _run_logs）
    std::mutex logs_mutex;
    std::vector<std::pair<std::string, std::string>> run_logs;  // (run_name, path)

    std::function<double()> clock;

    double Now() const {
        if (clock) return clock();
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return std::chrono::duration<double>(now).count();
    }

    // -------------------------------------------------------------------------
    // GUI 的 6 个步骤（含每步耗时）—— flowStatus 的 steps 数组
    // -------------------------------------------------------------------------
    //  为什么在这里算：flow.status 里的 Flow Statistics 表是**命令级**的，而 GUI 是
    //  6 个步骤；两者的对齐（命令名 -> GUI 步骤、同步骤多条命令耗时相加）放在
    //  flow_status.cpp 里，这里只负责"按模板顺序拼成 JSON"。
    //  1 s 缓存：TD 只在每个步骤结束时写 flow.status，flowStatus 每 2 s 轮询一次，
    //  没必要每次轮询都扫两个 run 目录。
    mutable std::mutex steps_mutex;
    mutable jsonrpc::Json steps_cache = jsonrpc::Json::array();
    mutable double steps_cached_at = 0.0;
    mutable bool steps_cached = false;

    // 永远返回 6 条、按 GUI 顺序；run 目录里没有的步骤补 pending（wall 记 0）。
    jsonrpc::Json StepsJson() const {
        const double now = Now();
        {
            std::scoped_lock lock(steps_mutex);
            if (steps_cached && now - steps_cached_at < 1.0) return steps_cache;
        }
        const std::vector<RunFlowSteps> runs = CollectRunsFlowSteps(RunsRoot());
        jsonrpc::Json steps = jsonrpc::Json::array();
        for (const FlowStep& tpl : GuiFlowSteps()) {
            const FlowStep* found = nullptr;
            const std::string* run_name = nullptr;
            for (const RunFlowSteps& run : runs) {
                for (const FlowStep& step : run.steps) {
                    if (std::string_view(step.name) != tpl.name) continue;
                    found = &step;
                    run_name = &run.run_name;
                    break;
                }
                if (found != nullptr) break;
            }
            const FlowStep& src = found != nullptr ? *found : tpl;
            jsonrpc::Json item = jsonrpc::Json::object();
            item["name"] = src.name;
            item["stage"] = src.stage;
            item["status"] = src.status;
            item["wall"] = src.wall;
            item["cpu"] = src.cpu;
            item["mem_mb"] = src.mem_mb;
            // syn / phy 两个 run 合并在同一个数组里，用 run 标出来源
            if (run_name != nullptr && !run_name->empty()) item["run"] = *run_name;
            steps.push_back(std::move(item));
        }
        {
            std::scoped_lock lock(steps_mutex);
            steps_cache = steps;
            steps_cached_at = now;
            steps_cached = true;
        }
        return steps;
    }

    FlowSession* Session() {
        std::scoped_lock lock(session_mutex);
        return session.get();
    }
    void SetSession(std::unique_ptr<FlowSession> value) {
        std::scoped_lock lock(session_mutex);
        session = std::move(value);
    }
    void KillSession() {
        std::scoped_lock lock(session_mutex);
        if (session) session->Kill();
    }
    std::string SessionError() {
        std::scoped_lock lock(session_mutex);
        return session ? session->LastError() : std::string();
    }

    bool Cancelled() const { return cancel.load(); }
    void SetCancel(bool value) { cancel.store(value); }

    void SetStallReason(std::string reason) {
        std::scoped_lock lock(mutex);
        stall_reason = std::move(reason);
    }
    std::string GetStallReason() {
        std::scoped_lock lock(mutex);
        return stall_reason;
    }

    void RememberRunLog(const std::string& run_name, std::string_view text) {
        const std::string path = ReportedRunLogPath(text);
        if (path.empty()) return;
        std::scoped_lock lock(logs_mutex);
        for (auto& [name, existing] : run_logs) {
            if (name == run_name) {
                existing = path;
                return;
            }
        }
        run_logs.emplace_back(run_name, path);
    }

    std::string ReportedLog(const std::string& run_name) {
        std::scoped_lock lock(logs_mutex);
        for (const auto& [name, path] : run_logs) {
            if (name == run_name) return path;
        }
        return {};
    }

    std::vector<std::string> RunLogCandidates(const std::string& run_name) {
        std::vector<std::string> paths;
        const std::string reported = ReportedLog(run_name);
        if (!reported.empty()) paths.push_back(Slashes(reported));
        paths.push_back(Join(RunDirOf(run_name), "run.log"));
        std::vector<std::string> out;
        for (const std::string& path : paths) {
            const std::string normalised = Slashes(path);
            bool seen = false;
            for (const std::string& existing : out) {
                if (_stricmp(existing.c_str(), normalised.c_str()) == 0) seen = true;
            }
            if (!seen) out.push_back(normalised);
        }
        return out;
    }

    std::string RunsRoot() const {
        return Join(owner->project_.dir, owner->project_.name + "_Runs");
    }
    std::string RunDirOf(const std::string& run_name) const { return Join(RunsRoot(), run_name); }

    // ---- 事件 ----
    void Emit(const std::string& type, const std::string& message,
              std::optional<bool> ok = std::nullopt, jsonrpc::Json extra = jsonrpc::Json::object()) {
        jsonrpc::Json payload = jsonrpc::Json::object();
        {
            std::scoped_lock lock(mutex);
            const double elapsed =
                state.started_at > 0.0 ? Round1(Now() - state.started_at) : 0.0;
            if (!message.empty()) {
                state.last_message = message;
                state.log.push_back(FormatLogLine(elapsed, state.stage, message));
                ++state.log_seq;  // P-C4：累计行号（供 flowStatus 的 sinceSeq 增量）
                state.log = TrimLog(std::move(state.log), 200);
            }
            if (type == "done" || type == "error") state.elapsed = elapsed;
            payload["runId"] = state.run_id;
            payload["type"] = type;
            payload["stage"] = state.stage;
            payload["elapsed"] = elapsed;
            payload["message"] = message;
            payload["ok"] = ok.has_value() ? jsonrpc::Json(*ok) : jsonrpc::Json(nullptr);
        }
        for (auto it = extra.begin(); it != extra.end(); ++it) payload[it.key()] = it.value();
        if (notify) {
            try {
                notify(payload);
            } catch (...) {
            }
        }
    }

    // 对应 Python _record：把一段输出拆成非空行逐条发 log
    void Record(std::string_view text) {
        const std::string normalised = NormaliseNewlines(text);
        std::size_t start = 0;
        while (start <= normalised.size()) {
            const std::size_t pos = normalised.find('\n', start);
            const std::string line = pos == std::string::npos
                                         ? normalised.substr(start)
                                         : normalised.substr(start, pos - start);
            std::string_view trimmed(line);
            while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
                trimmed.remove_prefix(1);
            }
            while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
                trimmed.remove_suffix(1);
            }
            if (!trimmed.empty()) Emit("log", std::string(trimmed));
            if (pos == std::string::npos) break;
            start = pos + 1;
        }
    }

    void SetStage(const std::string& stage) {
        {
            std::scoped_lock lock(mutex);
            state.stage = stage;
        }
        Emit("step", "Starting " + StageLabel(stage));
    }

    void LogToHost(const std::string& message) {
        if (!log) return;
        try {
            log(3, message);  // 3 = LSP MessageType.Log/Info
        } catch (...) {
        }
    }

    // ---- 运行目录 ----
    void ClearStopFlags() {
        for (const std::string& name : ListSubdirs(RunsRoot())) {
            const std::string stop = Join(RunDirOf(name), ".stop.f");
            if (IsFile(stop)) {
                // 统一写服务：stop 标记在 <prj>_Runs/<run>/ 下（kRun）；失败照旧忽略。
                platform::IgnoreResult(platform::writes::Remove(
                    owner->project_.dir, stop, false,
                    platform::writes::Options{.caller = "flow.stop_flag"}));
            }
        }
    }

    void WriteStopFiles() {
        for (const std::string& name : ListSubdirs(RunsRoot())) {
            if (name == "best_result") continue;
            (void)WriteTextFile(owner->project_.dir, Join(RunDirOf(name), ".stop.f"), "stop\n");
        }
    }

    std::string RunDir() const {
        std::scoped_lock lock(mutex);
        return run_dir;
    }
    void SetRunDir(const std::string& value) {
        std::scoped_lock lock(mutex);
        run_dir = value;
    }
    void SetStageRun(const std::string& value) {
        std::scoped_lock lock(mutex);
        stage_run = value;
    }
    std::string GetStageRun() {
        std::scoped_lock lock(mutex);
        return stage_run;
    }
    void SetStageStarted(double value) {
        std::scoped_lock lock(mutex);
        stage_started = value;
    }
    double GetStageStarted() {
        std::scoped_lock lock(mutex);
        return stage_started;
    }
    bool IsRunning() {
        std::scoped_lock lock(mutex);
        return state.running;
    }

    // -------------------------------------------------------------------------
    // 判定所需的现场快照
    // -------------------------------------------------------------------------
    RunSnapshot Snapshot(const std::string& run_name) {
        RunSnapshot snapshot;
        snapshot.run_name = run_name;
        const std::string dir = RunDirOf(run_name);
        snapshot.run_dir = dir;
        snapshot.run_dir_names = ListDir(dir);
        snapshot.project_name = owner->project_.name;
        snapshot.project_bit_exists = IsFile(Join(dir, owner->project_.name + ".bit"));

        for (const std::string& candidate : RunLogCandidates(run_name)) {
            if (IsFile(candidate)) {
                snapshot.run_log_tail = RunLogErrorTail(candidate);
                break;
            }
            const std::string reported = ReportedLog(run_name);
            if (!reported.empty() && Slashes(reported) == candidate) {
                snapshot.missing_run_log = candidate;
            }
        }
        return snapshot;
    }

    double RunActivityMtime(const std::string& run_name) {
        const std::string dir = RunDirOf(run_name);
        double newest = 0.0;
        for (const std::string& name : ListDir(dir)) {
            newest = std::max(newest, Mtime(Join(dir, name)));
        }
        return newest;
    }

    // step 非空 = 单步模式：等"这个步骤自己的 .begin.f"出现，而不是等"任意 .begin.f"
    //（单步时前面的步骤标记还在，用 RunStarted 会立刻返回 true，等于没等）。
    bool WaitForRunStart(const std::string& run_name, double timeout_seconds,
                         const std::string& step = {}) {
        const double deadline = Now() + timeout_seconds;
        const auto started = [&]() {
            const std::vector<std::string> names = ListDir(RunDirOf(run_name));
            if (step.empty()) return RunStarted(names);
            const auto has = [&names](const std::string& name) {
                return std::ranges::find(names, name) != names.end();
            };
            return has("." + step + ".begin.f") || has("." + step + ".end.f");
        };
        while (Now() < deadline) {
            if (!IsRunning() || Cancelled()) return false;
            if (started()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return started();
    }

    // -------------------------------------------------------------------------
    // 步骤
    // -------------------------------------------------------------------------
    Failure ImportDevice() {
        std::vector<std::string> candidates;
        if (!owner->options_.explicit_db.empty()) {
            candidates.push_back(owner->options_.explicit_db);
        } else {
            candidates = td::DbCandidates(owner->td_.root, owner->project_.family);
        }
        if (candidates.empty()) {
            return Fail("no device database (arch/*.db) under " + owner->td_.root);
        }

        std::string last_error;
        for (const std::string& db : candidates) {
            if (Cancelled()) return Fail("cancelled");
            FlowSession* session = Session();
            if (session == nullptr) return Fail("flow session not started");

            const std::string command =
                td::MakeImportDeviceCommand(db, owner->project_.device, owner->project_.speed);
            const std::string out = session->Run(command, 180.0);
            if (!td::HasError(out)) {
                Record("device: " + owner->project_.device + " (" + db + ")");
                return Ok();
            }
            last_error = ErrorLines(out, 1);
        }
        return Fail("import_device failed: " + last_error);
    }

    // -------------------------------------------------------------------------
    // 只跑 phy 但探针清单比 gate 网表新 → 自动补 syn
    // -------------------------------------------------------------------------
    // TD 的 ChipWatcher 实例是在 **Optimize Gate 之后**建立的（debug hub + OOC 综合），
    // 而 gate 属于 **syn** run。所以"改了 chip_debugger/user.mdn 只跑 phy"必然白跑
    // 5–10 分钟。实测（干净上下文 agent，2026-11-21）：只跑 phy → 位流成功但
    // `cw/` 里没有任何 watcher。与其让调用方踩一次，不如这里补 syn 并回一句说明。
    std::string PromoteSynWhenProbesDirty(std::vector<std::string>& stages) {
        if (stages.size() != 1 || stages.front() != "phy") return {};
        const std::string mdn = probe::MdnPath(owner->project_);
        const std::string gate_db = Join(RunDirOf("syn_1"), owner->project_.name + "_gate.db");
        const double mdn_time = Mtime(mdn);
        const double gate_time = Mtime(gate_db);
        if (mdn_time <= 0.0 || mdn_time <= gate_time) return {};
        stages.insert(stages.begin(), "syn");
        return "user.mdn is newer than syn_1's gate database, so syn was added; "
               "TD creates the ChipWatcher instance right after Optimize Gate";
    }

    // -------------------------------------------------------------------------
    // P0-3：探针必须在**正确的两个时点**插入（TD GUI 的时序）
    // -------------------------------------------------------------------------
    // GUI 的 flow 是 6 步：syn = Read Design / Optimize RTL / Optimize Gate，
    // phy = Optimize Placement / Optimize Routing / Generate Bitstream。
    // TD 的 ChipWatcher 时序（用户确认 + 实测）：
    //   ① **Read Design 完成之后**才能 mark_debug 信号（RTL 级网名此时可解析）；
    //   ② **Optimize Gate 完成之后**才能定采样时钟/深度 —— 也就是 watcher 实例
    //      （`auto_created_cwc1` + debug hub + OOC 综合）在这一刻被建立；
    //   ③ 然后跑 phy，watcher 才会被布局布线进 bit。
    //
    // 实测证据（2026-11-21，同一工程）：
    //   * 只在 rtl 步前插：syn 报告 `#mark_debug 64`，但 phy 的 insert_debugger 报
    //     `KIT-2501 : No mark_debug exists in the netlist`，最终**没有** watcher；
    //   * rtl 步前 + **gate 步后**各插一次：gate 步结束时报
    //     `KIT-1004 : import watcher inst auto_created_cwc1 completed, there are
    //      4 view node(s), 64 trigger net(s), 64 data net(s)`，并跑了
    //     `auto_created_cwc1` 的 OOC 综合；phy 里能看到 `auto_created_cwc1/...` 的网
    //     与 `cwc_jtck` 时钟；最后用这份 bit 直接 `probe_capture` 成功（1024 点）。
    // 所以两个钩子都要挂：`syn_1 rtl beforestep` 负责 mark_debug，
    // `syn_1 gate afterstep` 负责建立 watcher 实例（这一步最容易漏）。
    void EnsureProbeHook(const std::string& run_name) {
        if (!HasProbeMdn(owner->project_)) return;  // 没配探针就什么都不做
        // 综合只做到 gate：在 rtl 步骤前插探针；布局布线的 place 步骤前再插一次
        // （两次 run 是两条独立的流程，钩子不会自动继承）。
        // ⚠ 只在 **syn** 挂钩子。phy 的 place 再跑一次 `insert_debugger` 会在
        // "syn 已经建过 watcher" 的状态下把 opt_place 直接搞崩（实测 PRJ-8806：
        // 不挂这个钩子 phy 完全正常）。GUI 的 phy 是由 TD 自己的流程接管 watcher 的；
        // phy-only 的安全性由 PromoteSynWhenProbesDirty 自动补 syn 来保证。
        if (run_name != "syn_1") return;
        const std::string step = "rtl";

        {
            std::scoped_lock lock(hook_mutex);
            if (probe_hook_state.contains(run_name)) return;
        }

        // 脚本里的路径必须正斜杠：TD 的 Tcl 会把反斜杠当转义符吃掉。
        const std::string debugger_dir = probe::ChipDebuggerDir(owner->project_);
        const std::string insert_hook = Join(RunDir(), "probe_insert.tcl");

        // 写 `chip_debugger/user.cfg`（TD 格式的 watcher 配置）—— 这是 TD 真正读的探针配置，
        // 优先级高于 user.mdn。不写它，改 mdn 后 gate 仍按旧配置建 watcher（用户必须"reset" 的原因）。
        // 只在 syn 写；旧文件备份到 <state dir>/probe/user.cfg.bak（状态目录默认在系统 temp，不写工程）。
        {
            std::string user_cfg_error;
            if (probe::WriteUserCfgFromMdn(owner->project_, &user_cfg_error)) {
                Emit("log", run_name + ": rewrote chip_debugger/user.cfg from user.mdn");
            } else {
                // 写不出来（最常见：没有 gate 数据库 -> 拿不到采样时钟）时，**把旧 user.cfg
                // 挪走**，让 TD 回退到"按 user.mdn 自动建 watcher"。留着旧文件更糟：它与当前
                // mdn 不一致，TD 会按旧配置建 watcher，抓取时判 stale 直接拒绝。
                const std::string user_cfg = owner->project_.dir + "/chip_debugger/user.cfg";
                if (IsFile(user_cfg)) {
                    const std::string backup = fpgalsp::platform::state_dir(owner->project_.dir) +
                                               "/probe/user.cfg.stale.bak";
                    // 统一写服务：Copy（源=工程内生成文件，目标=状态目录 kState；自动建目录）。
                    platform::IgnoreResult(platform::writes::Copy(
                        owner->project_.dir, user_cfg, backup,
                        platform::writes::Options{.caller = "flow.user_cfg_backup"}));
                    // 统一删除：chip_debugger/*.cfg 是登记过的生成文件，writes::Remove 允许；
                    // 用户 .al/.adc/.sdc 仍一律拒绝。
                    platform::IgnoreResult(platform::writes::Remove(
                        owner->project_.dir, user_cfg, false,
                        platform::writes::Options{.caller = "flow.user_cfg_remove"}));
                    Emit("log", run_name + ": failed to generate user.cfg (" + user_cfg_error +
                                    "); moved the old file to " + backup +
                                    "; TD will build the watcher from user.mdn");
                } else {
                    Emit("log", run_name + ": failed to generate user.cfg: " + user_cfg_error);
                }
            }
        }

        // 写一个钩子脚本；失败返回空字符串（调用方只留痕、不判死）。
        const auto write_hook = [this](const std::string& path, const std::string& body) {
            if (WriteTextFile(owner->project_.dir, path, body)) return true;
            Emit("log", "cannot write hook script " + path +
                            "; falling back to TD default bare call (may be a silent no-op)");
            return false;
        };

        // 挂一个步骤钩子；老版本 TD 不认这个参数，只留痕、不判死。
        const auto set_hook = [this, &run_name](const std::string& step_name,
                                                const std::string& keyword,
                                                const std::string& hook_path) {
            // 先记住原值（空 = 原来没有钩子），流程结束后还原。
            const std::string key = run_name + " " + step_name + " " + keyword;
            {
                const std::string probe =
                    "set fpgalsp_q [get_param -run " + run_name + " " + step_name + " " + keyword +
                    "]; puts \"FPGALSP_HOOK_BEGIN$fpgalsp_q-FPGALSP_HOOK_END\"";
                const std::string out = RunCommand(probe, 120.0);
                std::string value;
                const std::size_t begin = out.find("FPGALSP_HOOK_BEGIN");
                const std::size_t finish = out.find("-FPGALSP_HOOK_END", begin);
                if (begin != std::string::npos && finish != std::string::npos) {
                    value = out.substr(begin + 17, finish - (begin + 17));
                }
                std::scoped_lock lock(hook_mutex);
                saved_hook_values[key] = value;
            }
            const std::string command = "set_param -run " + run_name + " " + step_name + " " +
                                        keyword + " " + td::TclQuoteGrouped(hook_path);
            const std::string out = RunCommand(command, 120.0);
            const bool applied = !td::HasFatal(out);
            if (!applied) {
                Emit("log", run_name + ": local TD does not support " + step_name + " " + keyword +
                                "; falling back to TD default bare call"
                                "(may be a silent no-op when chipDebugger is unset in "
                                "DefaultFlow.tcl): " +
                                ErrorLines(out, 2));
            }
            return applied;
        };

        // 采样时钟/深度 + disabled：只有在 `-cwc <配置>` 里给 TD 才会被采纳
        //（实测 depth 2048 生效；disable 也只能通过自写 cwc 表达）。
        // 参数来自 `fpga_probe_config{clock,depth,disabled}` 落盘的那份 config。
        // 与 TD GUI 的语义对齐：
        //   * `syn rtl`（= Optimize RTL，Read Design 之后）只做 mark_debug/insert；
        //   * `syn gate`（= Optimize Gate，结束后）才带上**采样深度/时钟/disable** 的配置。
        // GUI 里"完成 Optimize Gate 后才能设置深度/时钟"，所以把 `-cwc` 只挂在 gate 之后。
        // S-02：`insert_debugger {<dir>}` 的目录来自工程路径（不可信）。历史上裸拼
        // `"insert_debugger {" + dir + "}"`，路径里的 `}` 能提前闭合花括号。改走
        // TclQuoteGrouped：正常路径输出仍是 `{<dir>}`（逐字节不变），含 `}` 时退化成
        // 转义引号形态。
        std::string insert_body = "insert_debugger " + td::TclQuoteGrouped(debugger_dir);
        {
            const probe::ProbeBuildConfig build = probe::ReadProbeBuildConfig(owner->project_);
            // ⚠ `-cwc` 只给 **syn** 的 rtl/gate 步：watcher 是 gate 之后由 TD 建立的。
            // phy 的 place 步只做普通 insert_debugger —— 在 place 再喂一份"按 disabled
            // 改小过"的 cwc，TD 看到的 netlist 还是 4 总线/53 bit、配置却是 3/48，
            // opt_place 会直接崩（实测）。深度/时钟也同理，只在这一步生效。
            if (run_name == "syn_1" && build.apply_build_config &&
                (build.has_depth || build.has_clock || !build.disabled.empty())) {
                const probe::MdnConfig mdn = probe::ReadMdn(probe::MdnPath(owner->project_));
                std::string config_error;
                jsonrpc::Json config_info = jsonrpc::Json::object();
                // 优先"拿 TD 验证过的 cwc 当模板只打 enable/disable 补丁"：实测从零
                // 生成的 cwc 会让 phy 的 opt_place 崩（PRJ-8806），而模板 + 补丁
                // place 正常、disable 真的生效（4 总线/53 bit -> 3 总线/48 bit）。
                std::string cwc_text =
                    probe::BuildCwcFromTemplate(owner->project_, mdn, build, &config_error, &config_info);
                if (cwc_text.empty()) {
                    Emit("log", run_name + ": no usable cwc template; generating from scratch "
                                                  "(place may fail): " +
                                    config_error);
                    cwc_text = probe::BuildCwcFromConfig(owner->project_, mdn, build, &config_error,
                                                         &config_info, /*include_eram=*/true);
                }
                const std::string config_path = Join(RunDir(), "probe_config.cwc");
                if (!cwc_text.empty() && WriteTextFile(owner->project_.dir, config_path, cwc_text)) {
                    // S-02：同 insert_debugger —— 路径过 TclQuoteGrouped（正常路径逐字节不变）。
                    insert_body += " -cwc " + td::TclQuoteGrouped(config_path);
                    gate_cwc_path = config_path;
                    Emit("log", run_name + ": probe build options clock=" +
                                    (build.has_clock ? build.clock : std::string("<from cwc>")) +
                                    " depth=" + std::to_string(build.depth) +
                                    (build.disabled.empty()
                                         ? std::string()
                                         : " disabled=" + std::to_string(build.disabled.size()) +
                                               " items") +
                                    " (-cwc " + config_path + ")");
                } else {
                    Emit("log", run_name + ": cannot generate probe config; ignoring "
                                                  "clock/depth/disabled: " +
                                    (config_error.empty() ? std::string("write failed")
                                                          : config_error));
                }
            }
        }
        insert_body += '\n';

        // ⚠ 配置（`-cwc`：采样深度/时钟/disable）必须在 **rtl 之前**也交给 TD。
        // 实测对照（2026-11-22 02:0x）：
        //   * rtl+gate 都带 `-cwc` -> syn 建出正确 watcher（2 总线/32 bit）、phy place 正常；
        //   * 只挂在 gate 之后（严格照 GUI "gate 之后才能设深度/时钟"）-> syn 仍建出
        //     2/32 的 watcher，但 **phy place 直接崩**（PRJ-8806），因为 phy 看到的网表
        //     还是"未按 disable 裁剪"的版本。
        // 所以这里保持"两处都带"，与 GUI 的差别只是**交配置的时刻更早**，TD 实际仍是在
        // Optimize Gate 之后建立 watcher 时才消费它。
        const bool has_config = insert_body.contains(" -cwc ");
        if (!write_hook(insert_hook, insert_body)) {
            std::scoped_lock lock(hook_mutex);
            probe_hook_state[run_name] = false;
            return;
        }

        bool applied = set_hook(step, "tcl_beforestep", insert_hook);

        // syn 还要在 **gate 之后**再插一次：watcher 实例（clock/depth/hub/OOC）是在
        // "Optimize Gate 完成"那一刻建立的，缺了这一步 phy 只会看到一个空 watcher，
        // 最终 bit 里没有探针。这是本轮实测定位到的根因。
        // 带 `-cwc` 的那份只挂在这里（与 GUI "gate 之后才能设置深度/时钟"一致）。
        if (run_name == "syn_1") {
            applied = set_hook("gate", "tcl_afterstep", insert_hook) && applied;
        }
        {
            std::scoped_lock lock(hook_mutex);
            probe_hook_state[run_name] = applied;
        }
        if (applied) {
            Emit("log", run_name + ": probe hook installed (insert_debugger " +
                            td::TclQuoteGrouped(debugger_dir) +
                            (run_name == "phy_1" ? " + setup_debugger after bitgen" : "") + ")");
        }
    }

    // 清掉 phy 侧"已跑过"的痕迹：步骤标记、watcher 旁路文件、旧 bit。
    // 只删除**步骤标记与会被重新生成的产物**，不碰用户的 _Runs 之外的东西。
    void ResetDownstreamPhy() {
        const std::string phy = RunDirOf("phy_1");
        const std::string project_dir = owner->project_.dir;
        for (const char* step : {"opt_place", "opt_route", "bitgen"}) {
            for (const char* suffix : {".begin.f", ".end.f", ".error.f"}) {
                // 统一写服务：步骤标记在 <prj>_Runs/phy_1/（kRun）；失败照旧忽略。
                platform::IgnoreResult(platform::writes::Remove(
                    project_dir, phy + "/." + step + suffix, false,
                    platform::writes::Options{.caller = "flow.reset_step_marker"}));
            }
        }
        // 统一写服务：watcher 旁路目录（递归=旧 remove_all）与旧 bit（kRun）。
        platform::IgnoreResult(platform::writes::Remove(project_dir, phy + "/cw", true,
                                       platform::writes::Options{.caller = "flow.reset_cw"}));
        platform::IgnoreResult(platform::writes::Remove(
            project_dir, phy + "/" + project_name() + ".bit", false,
            platform::writes::Options{.caller = "flow.reset_bit"}));
    }

    std::string project_name() const { return owner->project_.name; }

    // 某个 run 的产物目录（<prj>_Runs/<run>），供按步骤启动时检查步骤标记。
    std::string StageRunDirOf(const std::string& run_name) const { return RunDirOf(run_name); }

    // 清掉某个 run 及其下游的步骤标记：GUI 的 reset run 语义。
    void ResetDownstreamOf(const std::string& run_name) {
        if (run_name == "syn_1") {
            ResetDownstreamPhy();
            const std::string syn = RunDirOf("syn_1");
            for (const char* step : {"read_design", "opt_rtl", "opt_gate"}) {
                for (const char* suffix : {".begin.f", ".end.f", ".error.f"}) {
                    // 统一写服务：syn 步骤标记（kRun）；失败照旧忽略。
                    platform::IgnoreResult(platform::writes::Remove(
                        owner->project_.dir, syn + "/." + step + suffix, false,
                        platform::writes::Options{.caller = "flow.reset_step_marker"}));
                }
            }
        }
    }

    // 单步运行前的清标记：只清"这一步及其之后"的步骤标记（前面的步骤产物要留着，
    // 否则 Read Design 都得跟着重跑），并让下游 run 的产物作废。
    // 为什么不用 TD 的命令：`reset_runs` 不接受 `-step`（实测 USR-8011），`reset_run`
    // 在 CLI 里根本不存在（invalid command name），所以标记只能由我们按 GUI 语义删。
    void ClearStepMarkersFrom(const std::string& run_name, const std::string& step) {
        std::vector<std::string> steps;
        if (run_name == "syn_1") {
            steps = {"read_design", "opt_rtl", "opt_gate"};
        } else if (run_name == "phy_1") {
            steps = {"opt_place", "opt_route", "bitgen"};
        } else {
            return;
        }
        const auto first = std::ranges::find(steps, step);
        if (first == steps.end()) return;
        const std::string dir = RunDirOf(run_name);
        for (auto it = first; it != steps.end(); ++it) {
            for (const char* suffix : {".begin.f", ".end.f", ".error.f"}) {
                // 统一写服务：run 的步骤标记（kRun）；失败照旧忽略。
                platform::IgnoreResult(platform::writes::Remove(
                    owner->project_.dir, dir + "/." + *it + suffix, false,
                    platform::writes::Options{.caller = "flow.reset_step_marker"}));
            }
        }
        if (run_name == "syn_1") {
            // 综合中间产物变了 -> 整个 phy run 作废（标记、watcher 旁路、旧 bit）
            ResetDownstreamPhy();
        } else {
            // phy 任一步重跑都会让 watcher 旁路/位流作废（bitgen 会重新生成）
            platform::IgnoreResult(platform::writes::Remove(
                owner->project_.dir, dir + "/cw", true,
                platform::writes::Options{.caller = "flow.reset_cw"}));
            platform::IgnoreResult(platform::writes::Remove(
                owner->project_.dir, dir + "/" + project_name() + ".bit", false,
                platform::writes::Options{.caller = "flow.reset_bit"}));
        }
        // 统计表里"这一步及下游"的耗时行也要清掉：CollectFlowSteps 会用"表里有耗时"
        // 把 pending 升级成 done，只删标记不动表的话，右键 Reset and Run 跑完 Read Design
        // 后 Optimize RTL/Gate 仍显示 done（2026-11-22 运行期审计实测）。
        for (const char* table : {"flow.status", "place_flow.status", "route_flow.status"}) {
            const std::string path = dir + "/" + table;
            std::error_code table_ec;
            if (!std::filesystem::is_regular_file(std::filesystem::path(path), table_ec)) continue;
            const std::string text = ReadTextFile(path);
            const std::string stripped = StripFlowStatusFromMarker(text, step);
            if (stripped != text) {
                platform::IgnoreResult(platform::writes::Write(owner->project_.dir, path, stripped,
                                              platform::writes::Options{
                                                  .caller = "flow.status_table",}));
            }
        }
    }

    Failure RunStage(const std::string& run_name, int jobs, const std::string& step = {}) {
        ClearStopFlags();
        if (step.empty()) {
            // GUI 语义：运行 syn（Read Design / Optimize RTL / Optimize Gate）后，
            // phy 的三步必须回到 "not run" —— 因为它们依赖 syn 的产物，旧产物已经作废。
            // 实现：删掉 phy_1 的步骤标记与 watcher 产物（bit 也不再可信）。
            if (run_name == "syn_1") {
                ResetDownstreamPhy();
            }
            Emit("progress", "reset_runs {" + run_name + "}");
            // B7 / S-01：run_name 目前都是内部常量（syn_1/phy_1），但仍按"不可信"处理，
            // 走 TclQuoteGrouped —— 正常名字输出与旧实现逐字节相同（`{ syn_1 }`）。
            Record(RunCommand("reset_runs " + td::TclQuoteGrouped(" " + run_name + " "), 120.0));
        } else {
            // 单步：标记已在 Worker 里、open_project **之前**清过了（TD 打开工程时就把
            // 步骤状态读进内存，见 Worker 里的注释），这里直接按 -step 启动即可。
            Emit("progress", "run step " + step);
        }

        // ⚠ 必须放在 reset 之后：reset 会把 run 重新初始化，钩子要在 launch 之前重新挂上
        //   （set_param 本身幂等，见 EnsureProbeHook 的短路）。
        EnsureProbeHook(run_name);

        // `-jobs` 是 TD multirun 的**并发 run 数**（1~6，PRJ-8802）；单步执行（-step）时
        // TD 要求最大并发只能为 1（PRJ-8803），所以单步固定传 1。
        const int launch_jobs = step.empty() ? std::clamp(jobs, 1, 6) : 1;
        std::string launch = "launch_runs " + td::TclQuoteGrouped(" " + run_name + " ");
        if (!step.empty()) launch += " -step " + step;
        launch += " -jobs " + std::to_string(launch_jobs);
        Emit("progress", step.empty() ? ("launch_runs {" + run_name + "} -jobs " +
                                         std::to_string(launch_jobs))
                                      : ("launch_runs {" + run_name + "} -step " + step +
                                         " -jobs 1 (single step)"));
        std::string out = RunCommand(launch, 300.0);
        RememberRunLog(run_name, out);
        // ⚠ 这里只能用 HasFatal（只看 ERROR），不能用 HasError：
        //   HasError 把 `<CODE> CRITICAL-WARNING` 也算失败，而 TD 2026.2_SP1 起
        //   read_adc 的 CRITICAL-WARNING 不再中断 Flow —— 已经正常跑完的 run 也会把这
        //   类警告留在 stdout 上，用 HasError 会在**启动阶段**就把成功的 run 判死，
        //   而且完全不看产物。同一个坑在 probe.cpp 的 open_project 上已经踩过一次
        //   （真实工程自带的 HDL-7225 CRITICAL-WARNING）。
        //   run 真正的成败由下面的 wait_run + DecideRunOutcome（产物优先）决定。
        if (td::HasFatal(out)) {
            Record(out);
            RunSnapshot snapshot = Snapshot(run_name);
            return Fail("launch_runs " + run_name + " failed: " +
                        BuildFailureDetail(out, ErrorMarkers(snapshot.run_dir_names),
                                           snapshot.run_log_tail, snapshot.run_dir));
        }
        Record(out);
        // 非致命警告仍然要留痕，不能静默吞掉
        if (td::HasError(out)) {
            Emit("log", run_name + ": TD reported warnings during launch (not fatal): " +
                            ErrorLines(out, 3));
        }

        if (!WaitForRunStart(run_name, owner->options_.start_timeout_seconds, step)) {
            return Fail(run_name +
                        " did not start: no run trace (.read_design.begin.f / run.log) appeared. "
                        "The most common cause is an empty device_name in settings.cfg (PRJ-8001) "
                        "or a stale TD process; see " +
                        RunDirOf(run_name) + " and " + RunDir());
        }

        const double started = Now();
        SetStageRun(run_name);
        SetStageStarted(started);
        SetStallReason({});

        out = RunCommand("wait_run " + td::TclQuote(run_name) + " -quiet",
                         owner->options_.timeout_seconds);
        RememberRunLog(run_name, out);
        SetStageRun({});
        const double elapsed = Now() - started;

        RunSnapshot snapshot = Snapshot(run_name);
        const RunOutcome outcome = DecideRunOutcome(snapshot, out);
        if (outcome.accepted) {
            if (outcome.tolerated_prj_error) {
                // 产物齐全、只是 TD 报了个 PRJ-8806：记下原文与结论，便于事后追查
                Record(out);
                Emit("log", run_name +
                                " completed despite TD PRJ-8806; artifacts are present");
            } else if (!outcome.warnings_only.empty()) {
                // 产物齐全、TD 只报了 CRITICAL-WARNING（TD 2026.2_SP1 起 read_adc 之类
                // 的警告不再中断流程）：接受为成功，但必须把警告原文透出来。
                Record(out);
                Emit("log", run_name + " completed with TD warnings (not fatal): " +
                                outcome.warnings_only);
            }
        } else {
            return Fail(run_name + " failed: " + outcome.failure_detail);
        }

        // TD 的信息级消息（`KIT-2501 : ...`）不带 severity 词，HasError/HasFatal 都
        // 看不见，但它们往往正是"探针没进 bit"的唯一线索 —— 留痕，但**不**判失败。
        if (td::HasNotice(out)) {
            Emit("log", run_name + ": TD notices (not errors): " + td::NoticeLines(out, 3));
        }

        // ---------------------------------------------------------------------
        // P0-1：phy 跑完必须确认"探针真的进 bit 了吗"
        // ---------------------------------------------------------------------
        // 实测：agent 改完探针清单跑 flow，TD 的 insert_debugger 静默不生效
        // （KIT-2501 : No mark_debug exists in the netlist），但 flow 仍返回
        // ok:true、时序正常、bit 照常产出 —— 板上根本抓不到数据，agent 却查不出
        // 原因。能拿到的事实只有产物：<runs>/phy_1/cw/compiled.cwc（ChipWatcher 配置），
        // 它不存在或解析不出 net 就说明探针没编进 bit。
        bool watcher_present = false;
        int watcher_net_count = 0;
        std::string cwc_path;
        bool watcher_built = false;  // gate 之后是否建出了 watcher 实例（看 OOC 产物）
        if (run_name == "phy_1") {
            cwc_path = probe::CompiledCwc(owner->project_);
            watcher_present = IsFile(cwc_path);
            if (watcher_present) watcher_net_count = probe::ReadCwc(cwc_path).net_count;
            // batch/CLI 驱动下 TD 不写 compiled.cwc（只有 GUI 的 ChipWatcher 会存），
            // 但 gate 之后若真的建了 watcher，`<run>/cw/` 下会有 `auto_created_cwc*`
            // 目录（含 `*_ooc.db` / `*_watcherInst.sv`）。用这个作为"探针确实编进去了"的
            // 第二判据 —— 否则会误报失败（2026-11-21 实测：bit 里已有 watcher，
            // 直接 probe_capture 抓到了 1024 点，但 compiled.cwc 仍然不存在）。
            for (const std::string& name : ListDir(Join(RunDirOf("syn_1"), "cw"))) {
                if (!name.contains("cwc")) continue;
                watcher_built = true;
                break;
            }

            // phy 完成后用**新**位流的 ERAM + 我们指定的 clock/depth 写回 sidecar
            // （批量 launch_runs 不写 compiled.cwc，而 capture 需要它）。
            // 单步模式只有跑到 bitgen 时才算"位流完成"：只跑 place/route 时写 sidecar
            // 会拿旧 bid 的几何去配新 db，反而制造不一致。
            const bool phy_final_step = step.empty() || step == "bitgen";
            if (phy_final_step && HasProbeMdn(owner->project_)) {
                const jsonrpc::Json written =
                    gate_cwc_path.empty()
                        ? probe::WriteCompiledCwcAfterPhy(owner->project_)
                        : probe::WriteCompiledCwcFromGate(owner->project_, gate_cwc_path);
                if (written.value("ok", false)) {
                    Emit("log", run_name + ": wrote phy_1/cw/compiled.cwc (depth " +
                                    std::to_string(written.value("depth", 0)) + ", " +
                                    std::to_string(written.value("net_count", 0)) + " nets)");
                    if (!watcher_present) {
                        watcher_present = true;
                        watcher_net_count = written.value("net_count", 0);
                    }
                } else {
                    Emit("log", run_name + ": could not write compiled.cwc: " +
                                    written.value("reason", std::string("unknown")));
                }
            }

            // ⚠ 只有**确实配了探针**（chip_debugger 下有非空 *.mdn）的工程才强制；
            //   没配探针的普通工程必须继续成功 —— 回归红线。
            if (phy_final_step && HasProbeMdn(owner->project_) && !watcher_built &&
                (!watcher_present || watcher_net_count == 0)) {
                // 优先带出 `KIT-*`：那才是"探针为什么没进去"的真正诊断。
                // RUN-/PRJ-/ARC- 这些运行时噪声（start command / Waiting for run）只会误导。
                std::string said;
                {
                    const std::string all = td::NoticeLines(out, 24);
                    std::size_t start = 0;
                    while (start < all.size()) {
                        const std::size_t sep = all.find(" / ", start);
                        const std::string one =
                            all.substr(start, sep == std::string::npos ? std::string::npos
                                                                      : sep - start);
                        if (one.contains("KIT-")) {
                            said = said.empty() ? one : std::format("{} / {}", said, one);
                            if (said.size() > 400) break;
                        }
                        if (sep == std::string::npos) break;
                        start = sep + 3;
                    }
                    if (said.empty()) said = td::NoticeLines(out, 2);
                }
                return Fail(
                    run_name + " finished but the ChipWatcher probe is not in the bitstream (" +
                    cwc_path + (watcher_present ? " parsed to 0 nets)" : " is missing)") +
                    ": TD said: " +
                    (said.empty() ? std::string("no mark_debug exists in the netlist") : said) +
                    " -- the probe was not compiled into the bitstream; check that the "
                    "chip_debugger directory is actually used by insert_debugger (" +
                    probe::ChipDebuggerDir(owner->project_) + ")");
            }
        }

        jsonrpc::Json extra = jsonrpc::Json::object();
        extra["run"] = run_name;
        extra["runElapsed"] = Round1(elapsed);
        if (run_name == "phy_1") {
            // 无条件透出事实（present/net_count）：agent 不必再去猜 compiled.cwc 在不在。
            // 失败路径上面已经 return，那里 watcher 必然是 present=false 或 net_count=0。
            jsonrpc::Json watcher = jsonrpc::Json::object();
            watcher["present"] = watcher_present;
            watcher["net_count"] = watcher_net_count;
            extra["watcher"] = watcher;
        }
        // std::format 而不是 char[160] + snprintf：run 名来自用户，定长缓冲截断
        // 可能切在多字节 UTF-8 序列中间，坏字节会进 window/logMessage。
        // 格式串与 printf 版逐字节一致（"%s complete (%.1fs)" -> "{} complete ({:.1f}s)"）。
        const std::string message = std::format("{} complete ({:.1f}s)", run_name, elapsed);
        Emit("step", message, std::nullopt, extra);
        return Ok();
    }

    std::string RunCommand(const std::string& tcl, double timeout_seconds) {
        FlowSession* session = Session();
        if (session == nullptr) return {};
        return session->Run(tcl, timeout_seconds);
    }

    Failure RunRouteOnly() {
        const std::string phy_dir = RunDirOf("phy_1");
        std::vector<std::string> candidates;
        for (const std::string& name : ListDir(phy_dir)) {
            if (!EndsWith(name, "_place.db") && !EndsWith(name, "_route.db")) continue;
            const std::string path = Join(phy_dir, name);
            if (IsFile(path)) candidates.push_back(path);
        }
        if (candidates.empty()) {
            return Fail("No reusable placement database (no *_place.db under " + phy_dir +
                        "): run Place & Route first");
        }
        std::ranges::sort(candidates,
                  [](const std::string& a, const std::string& b) { return Mtime(a) > Mtime(b); });
        const std::string source_db = Slashes(candidates.front());

        SetStage("route");
        Emit("progress", "import_db " + BaseName(source_db));
        std::string out = RunCommand("import_db " + td::TclQuoteGrouped(source_db), 300.0);
        if (td::HasFatal(out)) return Fail("import_db failed: " + ErrorLines(out));

        const double t0 = Now();
        out = RunCommand("route", owner->options_.timeout_seconds);
        if (td::HasFatal(out)) return Fail("route failed: " + ErrorLines(out));
        Emit("step", std::format("route complete ({:.1f}s)", Now() - t0));

        for (const char* command : {"fix_hold", "update_timing -mode final"}) {
            out = RunCommand(command, 300.0);
            if (td::HasFatal(out)) return Fail(std::string(command) + " failed: " + ErrorLines(out));
        }

        const std::string dir = RunDir();
        const std::string bit = Slashes(Join(dir, owner->project_.name + ".bit"));
        const std::string timing = Join(dir, "route_timing.rpt");
        const std::string qor = Join(dir, "route.qor");
        const std::string area = Join(dir, "route.area");

        std::vector<std::pair<std::string, std::string>> produced_targets = {
            {"bitgen -bit " + td::TclQuoteGrouped(bit), bit},
            {"report_timing_summary -file " + td::TclQuoteGrouped(timing), timing},
            {"report_qor -step route -file " + td::TclQuoteGrouped(qor), qor},
            {"report_area -file " + td::TclQuoteGrouped(area), area},
        };
        std::vector<std::pair<std::string, std::string>> produced;  // (扩展名, 路径)
        for (const auto& [command, target] : produced_targets) {
            out = RunCommand(command, 900.0);
            if (td::HasFatal(out)) Record(out);
            if (IsFile(target)) {
                const std::size_t dot = BaseName(target).find_last_of('.');
                produced.emplace_back(dot == std::string::npos ? std::string()
                                                               : BaseName(target).substr(dot + 1),
                                      Slashes(target));
            }
        }

        const auto pick = [&produced](const std::string& key) {
            for (const auto& [name, path] : produced) {
                if (name == key) return path;
            }
            return std::string();
        };

        jsonrpc::Json payload = jsonrpc::Json::object();
        payload["kind"] = "route_only";
        payload["generatedAt"] = Now();
        payload["elapsed"] = Round1(Now() - started_at_value());
        payload["source_db"] = source_db;
        payload["bit"] = pick("bit");
        payload["timing"] = pick("rpt");
        payload["qor"] = pick("qor");
        payload["area"] = pick("area");

        const std::string cache = owner->options_.cache_root;
        if (MakeDirs(owner->project_.dir, cache)) {
            (void)WriteTextFile(owner->project_.dir, Join(cache, "last_flow.json"),
                                jsonrpc::Serialize(payload, /*compact=*/false));
        }

        Emit("step", "Incremental flow: rerunning route only (reusing " + BaseName(source_db) +
                         ")");
        return Ok();
    }

    double started_at_value() {
        std::scoped_lock lock(mutex);
        return state.started_at;
    }

    // -------------------------------------------------------------------------
    // 心跳 / 看门狗
    // -------------------------------------------------------------------------
    void Heartbeat(std::uint64_t generation, const std::vector<std::string>& stages) {
        (void)stages;
        std::string last_message;
        std::vector<std::pair<std::string, std::string>> seen_warnings;
        static const RE2 kWarningRe(
            R"([A-Z][A-Z0-9]{1,5}-\d{3,5}\s+(?:ERROR|CRITICAL-WARNING|WARNING)|)"
            R"(\b(?:ERROR|CRITICAL-WARNING|WARNING)\b)");

        // 只服务自己那一次 run：generation 变了（新的一次 Start）就立刻退出，
        // 否则新 run 把 state.running 重新置 true，旧心跳会被"复活"永不退出。
        while (!heartbeat_stop.load() && generation == heartbeat_generation.load()) {
            std::string stage;
            {
                std::scoped_lock lock(mutex);
                if (!state.running || generation != heartbeat_generation.load()) return;
                stage = state.stage;
            }
            if (stage != "syn" && stage != "phy") {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            const std::string run_name = stage == "syn" ? "syn_1" : "phy_1";
            const std::string run_base = RunDirOf(run_name);

            std::string log_path;
            for (const std::string& candidate : RunLogCandidates(run_name)) {
                if (IsFile(candidate)) {
                    log_path = candidate;
                    break;
                }
            }
            if (log_path.empty()) {
                const std::vector<std::string> candidates = RunLogCandidates(run_name);
                if (!candidates.empty()) log_path = candidates.front();
            }

            std::vector<std::string> tail;
            // log_path 已在上面用 IsFile 选过，这里不再重复 stat。
            if (!log_path.empty()) {
                // 只读尾部 20000 字节（原实现读全文再截，长流程里是 MB 级的重复 IO）。
                const std::string text = ReadTextFileTail(log_path, 20000);
                const std::string normalised = NormaliseNewlines(text);
                const std::size_t from = 0;
                std::size_t start = from;
                while (start <= normalised.size()) {
                    const std::size_t pos = normalised.find('\n', start);
                    tail.push_back(pos == std::string::npos
                                       ? normalised.substr(start)
                                       : normalised.substr(start, pos - start));
                    if (pos == std::string::npos) break;
                    start = pos + 1;
                }
                // 新出现的告警行转成 log（去重）
                for (const std::string& line : tail) {
                    std::string_view trimmed(line);
                    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
                        trimmed.remove_prefix(1);
                    }
                    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
                        trimmed.remove_suffix(1);
                    }
                    if (trimmed.empty() || !RE2::PartialMatch(trimmed, kWarningRe)) {
                        continue;
                    }
                    bool seen = false;
                    for (const auto& [path, text_line] : seen_warnings) {
                        if (path == log_path && text_line == trimmed) seen = true;
                    }
                    if (seen) continue;
                    seen_warnings.emplace_back(log_path, std::string(trimmed));
                    const std::string clipped = trimmed.size() > 300
                                                    ? std::string(trimmed.substr(0, 300))
                                                    : std::string(trimmed);
                    Emit("log", "[run.log] " + clipped);
                }
            }

            std::string phase;
            std::string message;
            if (!tail.empty()) {
                const PhaseDetection detection = DetectProgress(tail);
                phase = detection.phase;
                message = detection.message;
            } else {
                // 没有 run.log：用 TD 写下的步骤标记推导进度
                const std::vector<std::string> done = CompletedStepsFromMarkers(ListDir(run_base));
                if (!done.empty()) {
                    for (const PhaseToken& token : PhaseTokens()) {
                        if (std::string(token.token) == done.back()) phase = token.label;
                    }
                    message = "Completed steps: ";
                    for (std::size_t i = 0; i < done.size(); ++i) {
                        if (i != 0) message += ", ";
                        message += done[i];
                    }
                }
            }

            // 取消：先让 TD 自己按 .stop.f 收尾，超过宽限期才强杀
            if (Cancelled()) {
                const double grace = owner->options_.cancel_kill_grace_seconds;
                if (grace <= 0.0 || Now() - cancel_at.load() > grace) {
                    KillSession();
                    return;
                }
            }

            // stall 看门狗
            const std::string active = GetStageRun();
            if (!active.empty()) {
                const double activity = RunActivityMtime(active);
                const double now = Now();
                const std::string reason =
                    StallReason(activity, now, GetStageStarted(), owner->options_.stall_seconds);
                if (!reason.empty()) {
                    SetStallReason(std::format("{} {}", active, reason));
                    Emit("error", std::format("Watchdog: {} {}", active, reason));
                    KillSession();
                    return;
                }
            }

            if (!message.empty() && message != last_message) {
                last_message = message;
                Emit("progress",
                     phase.empty() ? message : std::format("{} · {}", phase, message));
            }
            std::this_thread::sleep_for(
                std::chrono::milliseconds(static_cast<int>(owner->options_.heartbeat_seconds *
                                                           1000.0)));
        }
    }

    // -------------------------------------------------------------------------
    // worker
    // -------------------------------------------------------------------------
    void Worker(const std::string& run_id, std::vector<std::string> stages, int jobs,
                const std::string& single_step) {
        // 单步模式：只跑那一步（`launch_runs <run> -step <step>`），不再整条 run 重跑。
        const bool syn_step = single_step == "read_design" || single_step == "opt_rtl" ||
                              single_step == "opt_gate";
        const bool phy_step = single_step == "opt_place" || single_step == "opt_route" ||
                              single_step == "bitgen";
        const std::string dir = Join(owner->options_.flow_root, run_id);
        SetRunDir(dir);
        if (owner->options_.write_run_logs) (void)MakeDirs(owner->project_.dir, dir);

        // TD GUI 打开工程时会重新扫描模块引用关系并刷新 .al 里的 AutoExcluded 标记，
        // 而 CLI 的 open_project 不做这件事：过期的 AutoExcluded="true" 会让 syn 的
        // read_design 把实际被例化的模块当黑盒（HDL-8007 → PRJ-8806），flow 失败而
        // 同一个工程 GUI 跑却成功（2026-12-16 Y:\corpus_zeta：sub_check）。
        // 开跑前做同方向的刷新：只解除"模块能从 top 真实例化到达"的文件的排除。
        try {
            const std::string al_text = ReadTextFile(owner->project_.al_path);
            if (!al_text.empty()) {
                const hdl::AutoExcludeRefresh refreshed =
                    hdl::RefreshStaleAutoExcluded(owner->project_, al_text);
                if (refreshed.changed) {
                    // 统一写服务（原子写 + 审计），不直接 std::ofstream。
                    const bool written = WriteTextFile(owner->project_.dir,
                                                       owner->project_.al_path,
                                                       refreshed.new_al_text);
                    if (written) {
                        for (const std::string& rel : refreshed.unexcluded) {
                            Emit("log", "auto-exclude refresh: un-excluded " + rel +
                                            " (its module is reachable from top)");
                        }
                        Emit("progress", "project refreshed: " +
                                              std::to_string(refreshed.unexcluded.size()) +
                                              " file(s) no longer auto-excluded");
                    } else {
                        Emit("log", "auto-exclude refresh: cannot write " +
                                        owner->project_.al_path);
                    }
                }
            }
        } catch (...) {
            // 刷新只是修复过期标记：失败不阻断 flow（TD 的行为与之前一致）。
        }

        // 同一个 FlowRunner 可以被反复 Start，而每次 Worker 都会新建一个 TD 会话 ——
        // 上一次 flow 里的 set_param 不继承到新会话，所以钩子状态必须清空重设。
        {
            std::scoped_lock lock(hook_mutex);
            probe_hook_state.clear();
        }

        // A-2：用 std::jthread 取代"std::thread + JoinOnExit guard"。
        //   Worker 里有 **7 处**提前 return（import_device 失败 / open_project 失败 /
        //   run 失败 / 取消 …），任何一处直接 return 都会让局部的 joinable std::thread
        //   在析构时 std::terminate() -> Windows __fastfail -> 进程以 0xC0000409 崩掉。
        //   以前靠一个手写 guard 保证 join，而那个 guard 自身**隐式可拷贝**（被按值
        //   传递/lambda 捕获时析构跑两次 -> 第二次 join 抛 std::system_error -> terminate）。
        //   现在 "析构必 join" 从约定变成类型保证：jthread 的析构自动 join，guard 不需要存在。
        //   ⚠ 不用 jthread 的 stop_token（停止仍走 heartbeat_stop + td::CancelToken）。
        std::jthread heartbeat_thread;
        try {
            {
                std::string joined;
                for (const std::string& stage : stages) {
                    if (!joined.empty()) joined += " + ";
                    joined += StageLabel(stage);
                }
                // 同上一处：stage 标签拼出来的文本不定长，char[256] 会截断在半路上
                const std::string message =
                    std::format("TD job started: {} (jobs={})", joined, jobs);
                Emit("start", message);
            }

            // 建会话（真实 TD 启动失败 -> 这里接管成 error，不让异常逃出线程）
            std::unique_ptr<FlowSession> session;
            try {
                // ⚠ 会话 cwd 必须是 **`.al` 所在目录**，不是本 run 的日志目录（`dir` 在
                //   %TEMP% 的 flow_root 下）。TD 用 cwd 解析 `.al` 里的相对源文件路径：
                //   工程被移动过（`.al` 的 `<Project Path>` 指向旧位置）时 cwd 就是唯一的
                //   工程根线索，落在 %TEMP% 会直接报 HDL-8007 cannot open Verilog file。
                //   run 日志仍写 `dir`（由 SetRunDir/RunDirOf 管理），两者互不影响。
                const std::string session_dir =
                    owner->project_.dir.empty() ? dir : owner->project_.dir;
                if (owner->options_.session_factory) {
                    session = owner->options_.session_factory(session_dir);
                } else {
                    session = std::make_unique<TdFlowSession>(owner->td_, session_dir);
                }
            } catch (const std::exception& exc) {
                FinishError(std::string("cannot start TD: ") + exc.what());
                return;
            }
            if (!session) {
                FinishError("cannot start TD session");
                return;
            }
            SetSession(std::move(session));

            if (owner->options_.heartbeat_seconds > 0.0) {
                const std::uint64_t generation = heartbeat_generation.load();
                heartbeat_thread = std::jthread([this, generation, stages]() {
                    // 看门狗线程同样不允许把异常带出去（它会在 Kill 会话后继续跑）
                    try {
                        Heartbeat(generation, stages);
                    } catch (...) {
                    }
                });
            }

            if (Failure failure = ImportDevice(); failure.failed) {
                FinishError(failure.reason);
                return;
            }

            // ⚠ 单步的标记清理必须发生在 **open_project 之前**：TD 在打开工程时就把
            //   "这一步跑过没有"读进内存了，之后再删 `.end.f` 只会得到
            //   `PRJ-8816 ERROR: Step read_design is already run.`（2026-11-22 实测：
            //   同一会话里先 open_project 再 file delete 仍然报 PRJ-8816，
            //   退出后先删标记再 open_project 就正常跑）。
            if (!single_step.empty()) {
                const std::string run_for_step = syn_step ? "syn_1" : "phy_1";
                ClearStepMarkersFrom(run_for_step, single_step);
                Emit("progress", "reset step " + single_step +
                                     " (downstream steps cleared; earlier steps kept)");
            }

            if (stages.size() == 1 && stages[0] == "route") {
                if (Failure failure = RunRouteOnly(); failure.failed) {
                    FinishError(failure.reason);
                    return;
                }
            } else {
                // TD 用**自己的 cwd** 解析 .al 里的相对路径；会话工作目录现在在系统 temp
                // （不污染工程），所以先 cd 到工程目录 —— 否则报
                // `HDL-8007 cannot open Verilog file '/al_ip/...'`，syn 会在缺源的情况下
                // "成功"跑完、探针一个都不建。cd 不会往工程里写日志。
                (void)RunCommand("open_project " + td::TclQuoteGrouped(Slashes(owner->project_.al_path)),
                         300.0);
                Emit("progress", "Project loaded: " + owner->project_.name);

                for (const std::string& stage : stages) {
                    if (stage == "syn") {
                        SetStage("syn");
                        if (Failure failure =
                                RunStage("syn_1", jobs, syn_step ? single_step : std::string());
                            failure.failed) {
                            FinishError(failure.reason);
                            return;
                        }
                    } else if (stage == "phy") {
                        SetStage("phy");
                        if (Failure failure =
                                RunStage("phy_1", jobs, phy_step ? single_step : std::string());
                            failure.failed) {
                            FinishError(failure.reason);
                            return;
                        }
                        // 单步跑 phy 的一步时不做 save_best_bits（位流还没生成完整）
                        if (single_step.empty()) {
                            Emit("progress", "save_best_bits");
                            Record(RunCommand("save_best_bits", 300.0));
                        }
                    }
                }
            }

            Emit("step", "Collecting reports");
            const reports::ReportsBundle bundle = reports::BuildReports(owner->project_);
            const jsonrpc::Json report_json = bundle.ToJson();

            if (Cancelled()) {
                FinishError("cancelled", /*cancelled=*/true);
                return;
            }

            const std::string summary = SummaryFromReports(report_json);
            RestoreProbeHooks();
            {
                std::scoped_lock lock(mutex);
                state.running = false;
                state.stage = "done";
                state.ok = true;
            }
            Emit("done", summary, true);
        } catch (const std::exception& exc) {
            FinishError(exc.what());
        } catch (...) {
            FinishError("unknown error");
        }

        // 收尾：停心跳、关会话
        heartbeat_stop.store(true);
        if (heartbeat_thread.joinable()) heartbeat_thread.join();
        // 注意：会话所有权在 SetSession 时已经转进 Impl，这里必须关 Impl 的那份。
        // （FinishError 里也关一次；重复 Close 是幂等的。）
        CloseSession();
    }

    void CloseSession() {
        std::scoped_lock lock(session_mutex);
        if (session) session->Close();
        session.reset();
    }

    // 把 set_param 写进 .al 的探针钩子还原成原值（空值 = 清空）。
    // 必须走 `set_param ... {}` —— 实测空值就是清除（get_param 回空）。
    void RestoreProbeHooks() noexcept {
        std::map<std::string, std::string> pending;
        {
            std::scoped_lock lock(hook_mutex);
            pending.swap(saved_hook_values);
        }
        for (const auto& [key, value] : pending) {
            std::istringstream parts(key);
            std::string run_name;
            std::string step_name;
            std::string keyword;
            parts >> run_name >> step_name >> keyword;
            if (run_name.empty() || step_name.empty() || keyword.empty()) continue;
            // 一律清空（默认值就是空）。**不要**回写抓到的原值：`get_param` 的输出在
            // TD 日志里会被掩码成 "NNN"，回写进去等于给 run 配了一个不存在的脚本，
            // 下一次 place 直接 PRJ-8806（实测踩过）。
            const std::string command =
                std::format("set_param -run {} {} {} {{}}", run_name, step_name, keyword);
            (void)value;
            try {
                RunCommand(command, 60.0);
            } catch (...) {
                // 还原失败不阻塞收尾
            }
        }
    }

    // 给 catch 处理器用的安全版：FinishError 自己绝不能再抛
    // （它是在异常处理路径上被调用的，抛出去就直接 terminate 了）
    void SafeFinishError(std::string reason) noexcept {
        try {
            FinishError(std::move(reason));
        } catch (...) {
        }
    }

    void FinishError(std::string reason, bool cancelled = false) {
        const bool was_cancelled = cancelled || Cancelled();
        std::string effective = was_cancelled ? std::string("cancelled") : std::move(reason);
        if (!was_cancelled) {
            const std::string stall = GetStallReason();
            if (!stall.empty()) effective = stall;
            if (effective.empty()) {
                const std::string session_error = SessionError();
                if (!session_error.empty()) effective = session_error;
            }
        }
        {
            std::scoped_lock lock(mutex);
            state.running = false;
            state.stage = was_cancelled ? "cancelled" : "error";
            state.ok = false;
            state.error = effective;
        }
        Emit("error", was_cancelled ? "Cancelled" : "Failed: " + effective, false);

        // 失败/取消也必须收尾（heartbeat 与 worker 的常驻路径都会走到这里）
        RestoreProbeHooks();
        heartbeat_stop.store(true);
        CloseSession();
        LogToHost(was_cancelled ? "flow cancelled" : "flow failed: " + effective);
    }
};

// -----------------------------------------------------------------------------
// 公开 API
// -----------------------------------------------------------------------------

FlowRunner::FlowRunner(project::Project project, td::TdChoice td, NotifyFn notify, LogFn log,
                       FlowOptions options)
    : impl_(std::make_unique<Impl>()),
      project_(std::move(project)),
      td_(std::move(td)),
      options_(std::move(options)) {
    if (options_.stall_seconds <= 0.0) options_.stall_seconds = StallSecondsFromEnv(600.0);
    if (options_.flow_root.empty()) options_.flow_root = DefaultFlowRoot(project_);
    if (options_.cache_root.empty()) options_.cache_root = DefaultCacheRoot(project_);
    impl_->owner = this;
    impl_->notify = std::move(notify);
    impl_->log = std::move(log);
    impl_->state.stage = "idle";
}

FlowRunner::~FlowRunner() {
    impl_->SetCancel(true);
    impl_->heartbeat_stop.store(true);
    impl_->KillSession();
    if (impl_->thread.joinable()) impl_->thread.join();
    std::scoped_lock lock(impl_->session_mutex);
    if (impl_->session) impl_->session->Close();
    impl_->session.reset();
}

void FlowRunner::SetClockForTest(std::function<double()> clock) {
    impl_->clock = std::move(clock);
}

jsonrpc::Json FlowRunner::Start(const std::vector<std::string>& stages, int jobs) {
    return StartInternal(stages, jobs, std::string());
}

jsonrpc::Json FlowRunner::StartInternal(const std::vector<std::string>& stages, int jobs,
                                        const std::string& single_step) {
    std::scoped_lock start_lock(impl_->start_mutex);
    std::vector<std::string> normalised = NormaliseStages(stages);
    // ------------------------------------------------------------------
    // 只跑 phy 但探针清单比 gate 网表新 → 自动补上 syn
    // ------------------------------------------------------------------
    // TD 的 ChipWatcher 实例是在 **Optimize Gate 之后**建立的（debug hub + OOC 综合），
    // 而 gate 属于 **syn** run。所以"改了 `chip_debugger/user.mdn` 只跑 phy"必然白跑
    // 5–10 分钟：insert_debugger 用的是旧的 gate 网表，watcher 不会重建。
    // 实测（干净上下文 agent，2026-11-21）：只跑 phy → 位流成功但 `cw/` 里没有 watcher。
    // 与其让它踩一次，不如这里直接补 syn，并在返回里说明（stagesRequested/stages）。
    // 单步模式下*只*跑那一步：不要因为"探针清单比 gate 网表新"就擅自补 syn，
    // 否则右键 Read Design 会变成"syn 三步 + phy 全跑"，与用户预期完全相反。
    std::string auto_added = single_step.empty() ? impl_->PromoteSynWhenProbesDirty(normalised)
                                                  : std::string();
    if (normalised.empty()) {
        jsonrpc::Json out = jsonrpc::Json::object();
        out["ok"] = false;
        out["error"] = "unknown stage; use syn / phy / all";
        return out;
    }

    std::string run_id;
    {
        std::scoped_lock lock(impl_->mutex);
        if (impl_->state.running) {
            jsonrpc::Json out = jsonrpc::Json::object();
            out["ok"] = false;
            out["error"] = "busy";
            out["runId"] = impl_->state.run_id;
            return out;
        }
        run_id = "flow_" + Hex8(static_cast<unsigned long long>(
                                    std::chrono::steady_clock::now().time_since_epoch().count()) ^
                                static_cast<unsigned long long>(
                                    std::chrono::system_clock::now().time_since_epoch().count()));
        impl_->cancel.store(false);
        impl_->cancel_at.store(0.0);
        impl_->heartbeat_stop.store(false);
        // 递增代号：上一个 worker 的心跳线程（即使还没 join）立刻作废，否则它会看到
        // 下面刚重置的 running=true 而永不退出，StartInternal 的 join 就会死锁。
        impl_->heartbeat_generation.fetch_add(1);
        impl_->state.running = true;
        impl_->state.stage = "starting";
        impl_->state.stages = normalised;
        impl_->state.run_id = run_id;
        impl_->state.started_at = impl_->Now();
        impl_->state.elapsed = 0.0;
        impl_->state.ok = std::nullopt;
        impl_->state.error.clear();
        impl_->state.last_message = "Preparing TD job";
        impl_->state.log.clear();
        // 与 launch 实际使用的值一致（TD multirun 并发上限 6，见 PRJ-8802）
        impl_->state.jobs = std::clamp(jobs > 0 ? jobs : 6, 1, 6);
        impl_->stall_reason.clear();
        impl_->run_dir.clear();
        impl_->stage_run.clear();
        impl_->stage_started = 0.0;
    }

    if (impl_->thread.joinable()) impl_->thread.join();
    // TD 手册 PRJ-8802：multirun 的并发上限是 6，`-jobs` 合法范围 1~6。它是"同时并行跑的
    // run 数"，不是单 run 内部的线程数（后者由 TD 按 CPU 核数自动开，run.log 里
    // "TMR-1041 ... N threads"）。我们一次只 launch 一个 run，这个值实际不起作用。
    const int effective_jobs = std::clamp(jobs > 0 ? jobs : 6, 1, 6);
    impl_->thread = std::thread([this, run_id, normalised, effective_jobs, single_step]() {
        // ⚠⚠ 这个 catch-all 是**强制**的，不是为了"优雅"：
        //   异常一旦逃出 std::thread 的函数体就会 std::terminate()，而 Windows 上
        //   terminate 走 __fastfail(FAST_FAIL_FATAL_APP_EXIT) -> 进程以 0xC0000409 崩掉。
        //   触发路径真实存在：取消时另一线程 Kill() 掉会话，阻塞中的
        //   td::TdSession::ReadUntil 会 throw TdError（见 PYTHON-BUGS P-16）。
        //   后台线程 + 外部中断的场景（stall 看门狗、heartbeat、未来任何 worker）同理。
        try {
            impl_->Worker(run_id, normalised, effective_jobs, single_step);
        } catch (const std::exception& exc) {
            // catch 处理器本身也必须 never-throw：SafeFinishError 里构造字符串可能抛，
            // 一旦抛出就会越过 std::thread 边界 -> std::terminate。
            try {
                impl_->SafeFinishError(std::string("unexpected: ") + exc.what());
            } catch (...) {
            }
        } catch (...) {
            try {
                impl_->SafeFinishError("unexpected non-std exception");
            } catch (...) {
            }
        }
    });

    jsonrpc::Json out = jsonrpc::Json::object();
    out["ok"] = true;
    out["runId"] = run_id;
    out["stages"] = normalised;
    if (!auto_added.empty()) {
        // 明确告诉调用方"你要的 phy 我补成了 syn+phy"，否则 agent 会以为只跑了 phy
        out["stagesRequested"] = stages;
        out["note"] = auto_added;
    }
    return out;
}

jsonrpc::Json FlowRunner::StartFromStep(const std::string& step, bool force, int jobs) {
    // GUI 的 6 步 -> 我们两个 run 的映射
    struct StepInfo {
        const char* name;   // GUI 名
        const char* run;    // syn_1 / phy_1
        const char* marker; // <run>/.<marker>.end.f
    };
    static constexpr auto kSteps = std::to_array<StepInfo>({
        {.name="read_design", .run="syn_1", .marker="read_design"}, {.name="opt_rtl", .run="syn_1", .marker="opt_rtl"},
        {.name="opt_gate", .run="syn_1", .marker="opt_gate"},       {.name="opt_place", .run="phy_1", .marker="opt_place"},
        {.name="opt_route", .run="phy_1", .marker="opt_route"},     {.name="bitgen", .run="phy_1", .marker="bitgen"},
    });
    const StepInfo* found = nullptr;
    for (const StepInfo& info : kSteps) {
        if (step == info.name) found = &info;
    }
    if (found == nullptr) {
        jsonrpc::Json out = jsonrpc::Json::object();
        out["ok"] = false;
        out["error"] = "unknown step; use read_design / opt_rtl / opt_gate / opt_place / "
                       "opt_route / bitgen (or a stage: syn / phy / all)";
        return out;
    }
    // Run（非 force）：这一步已经完成就直接跳过，不重跑（与 GUI 的 run 一致）。
    if (!force) {
        const std::string marker =
            impl_->StageRunDirOf(found->run) + "/." + found->marker + ".end.f";
        std::error_code ec;
        if (std::filesystem::is_regular_file(std::filesystem::path(marker), ec)) {
            jsonrpc::Json out = jsonrpc::Json::object();
            out["ok"] = true;
            out["skipped"] = true;
            out["step"] = std::string(found->name);
            out["reason"] = "step already completed (use reset to force a rerun)";
            return out;
        }
    }
    // 单步语义（与 TD GUI 的 "Run this step" 一致）：
    //   只清"这一步及其下游"的步骤标记 -> `launch_runs <run> -step <step>` 只跑这一步。
    // ⚠ 不能像以前那样 reset 整条 run 再 launch：那会把下游步骤一起重跑（实测用户
    //   右键 Read Design 时 syn 三步全跑），下游也不会显示 not run。
    // 前面的步骤产物保留（Read Design 的产物是 Opt RTL 的输入），下游 run 由
    // ClearStepMarkersFrom 里的 ResetDownstreamPhy 作废。
    jsonrpc::Json started =
        StartInternal({std::string(found->run) == "syn_1" ? "syn" : "phy"}, jobs, found->name);
    started["step"] = std::string(found->name);
    started["force"] = force;
    started["singleStep"] = true;
    return started;
}

jsonrpc::Json FlowRunner::Cancel() {
    bool running = false;
    {
        std::scoped_lock lock(impl_->mutex);
        running = impl_->state.running;
        if (!running) {
            jsonrpc::Json out = jsonrpc::Json::object();
            out["ok"] = true;
            out["note"] = "not running";
            return out;
        }
        impl_->cancel.store(true);
        impl_->cancel_at.store(impl_->Now());
    }
    // 先写 .stop.f：TD 的 flow 每一步都会检查它，多数情况下会自己干净退出。
    // 只有超过 cancel_kill_grace_seconds 还没停（或 grace=0）才强杀进程树。
    impl_->WriteStopFiles();
    if (options_.cancel_kill_grace_seconds <= 0.0) {
        impl_->KillSession();
        impl_->Emit("log", "Cancel requested (.stop.f written; terminating the TD process)");
    } else {
        impl_->Emit("log", "Cancel requested (.stop.f written; waiting for TD to stop)");
    }
    jsonrpc::Json out = jsonrpc::Json::object();
    out["ok"] = true;
    return out;
}

FlowState FlowRunner::Status() const {
    FlowState state;
    {
        std::scoped_lock lock(impl_->mutex);
        state = impl_->state;
    }
    if (state.running && state.started_at > 0.0) {
        state.elapsed = Round1(impl_->Now() - state.started_at);
    }
    state.log = TrimLog(std::move(state.log), 200);
    // GUI 的 6 个步骤（每步耗时）：run 目录里的标记文件 + flow.status 现算。
    // 没跑过 flow 时也是 6 条 pending —— 与 TD GUI 的 Flow 视图行数一致。
    state.steps = impl_->StepsJson();
    return state;
}

bool FlowRunner::WaitUntilIdle(double timeout_seconds) {
    const double deadline = impl_->Now() + timeout_seconds;
    while (impl_->Now() < deadline) {
        if (!impl_->IsRunning()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return !impl_->IsRunning();
}

}  // namespace fpgalsp::flow