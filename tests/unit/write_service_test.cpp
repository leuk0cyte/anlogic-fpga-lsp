// =============================================================================
//  tests/unit/write_service_test.cpp —— 统一写服务（platform::write_service）
// =============================================================================
//  重点钉住"路径策略"和"原子/备份/dry-run"这几条最容易写错、也最容易回归的规则：
//    * 工程目录里的 `.fpgalsp` 段一律拒绝（工程根反复长出 .fpgalsp 的根因防护）；
//    * kProject 只允许登记过的用户文件（.al/.adc/.sdc、chip_debugger/*.mdn）；
//    * kState / kRun 可写；dry_run 不落盘；backup 进 <state>/backup；
//    * 覆盖已有文件成功（原子写）；AppendLine 只允许非工程文件。
//  测试用 FPGALSP_STATE_DIR 把状态目录指到临时目录，避免污染真实的 %TEMP%。
// =============================================================================

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "platform/encoding.h"
#include "platform/never_throw.h"
#include "platform/path.h"
#include "platform/write_service.h"

namespace {

namespace fs = std::filesystem;
using fpgalsp::platform::writes::Classify;
using fpgalsp::platform::writes::Options;
using fpgalsp::platform::writes::Root;
using fpgalsp::platform::writes::Write;

std::string Slashes(std::string text) {
    for (char& c : text) {
        if (c == '\\') c = '/';
    }
    return text;
}

class WriteServiceTest : public ::testing::Test {
  protected:
    void SetUp() override {
        base_ = Slashes((fs::temp_directory_path() / "ws_write_test").string());
        fs::remove_all(base_);
        fs::create_directories(base_ + "/project/src");
        state_ = base_ + "/state";
        fs::create_directories(state_);
#ifdef _WIN32
        const char* previous = std::getenv("FPGALSP_STATE_DIR");
        saved_state_env_ = previous == nullptr ? std::string() : std::string(previous);
        _putenv_s("FPGALSP_STATE_DIR", state_.c_str());
        _putenv_s("FPGALSP_WRITE_AUDIT", "0");  // 单测不写审计文件，避免干扰断言
#else
        setenv("FPGALSP_STATE_DIR", state_.c_str(), 1);
        setenv("FPGALSP_WRITE_AUDIT", "0", 1);
#endif
        project_ = base_ + "/project";
        fs::create_directories(project_ + "/chip_debugger");
        fs::create_directories(project_ + "/prj_Runs/syn_1");
    }
    void TearDown() override {
#ifdef _WIN32
        _putenv_s("FPGALSP_STATE_DIR", saved_state_env_.c_str());
        _putenv_s("FPGALSP_WRITE_AUDIT", "");
#else
        unsetenv("FPGALSP_STATE_DIR");
        unsetenv("FPGALSP_WRITE_AUDIT");
#endif
        std::error_code ec;
        fs::remove_all(base_, ec);
    }

    bool Exists(const std::string& p) { return fs::is_regular_file(fs::path(p)); }
    std::string Read(const std::string& p) {
        return fpgalsp::platform::try_read_file_utf8(p).value_or(std::string());
    }

    std::string base_;
    std::string project_;
    std::string state_;
    std::string saved_state_env_;
};

TEST_F(WriteServiceTest, RejectsProjectLocalFpgalspSegment) {
    std::string error;
    Root root = Root::kState;
    EXPECT_FALSE(Classify(project_, project_ + "/.fpgalsp/cache/x.json", &root, &error));
    EXPECT_NE(error.find(".fpgalsp"), std::string::npos) << error;
    // 即使 .fpgalsp 出现在中间段也拒绝
    EXPECT_FALSE(Classify(project_, project_ + "/src/.fpgalsp/x.txt", &root, &error));
}

TEST_F(WriteServiceTest, StateWriteSucceedsAndCreatesParents) {
    const std::string target = state_ + "/cache/deep/x.json";
    const auto written = Write(project_, target, "{\"a\":1}", {.caller = "test.state"});
    EXPECT_TRUE(written.ok) << written.error;
    EXPECT_EQ(written.root, Root::kState);
    EXPECT_EQ(Read(target), "{\"a\":1}");
}

TEST_F(WriteServiceTest, ProjectFileWhitelist) {
    std::string error;
    Root root = Root::kState;
    // 允许：.al / .adc / .sdc / chip_debugger/*.mdn
    EXPECT_TRUE(Classify(project_, project_ + "/top.al", &root, &error));
    EXPECT_EQ(root, Root::kProject);
    EXPECT_TRUE(Classify(project_, project_ + "/pin.adc", &root, &error));
    EXPECT_TRUE(Classify(project_, project_ + "/top.sdc", &root, &error));
    EXPECT_TRUE(Classify(project_, project_ + "/chip_debugger/user.mdn", &root, &error));
    // 拒绝：普通源文件 / JSON / 未知目录
    EXPECT_FALSE(Classify(project_, project_ + "/top.v", &root, &error));
    EXPECT_FALSE(Classify(project_, project_ + "/build.json", &root, &error));

    const auto written = Write(project_, project_ + "/top.al", "<Project/>",
                               {.caller = "test.project"});
    EXPECT_TRUE(written.ok) << written.error;
    EXPECT_EQ(Read(project_ + "/top.al"), "<Project/>");
}

TEST_F(WriteServiceTest, RunDirectoryIsWritable) {
    const std::string target = project_ + "/prj_Runs/syn_1/flow.status";
    fpgalsp::platform::write_file_utf8(target, "old");
    const auto written = Write(project_, target, "new", {.caller = "test.run"});
    EXPECT_TRUE(written.ok) << written.error;
    EXPECT_EQ(written.root, Root::kRun);
    EXPECT_EQ(Read(target), "new");
}

TEST_F(WriteServiceTest, DryRunDoesNotTouchDisk) {
    const std::string target = state_ + "/cache/dry.json";
    const auto written = Write(project_, target, "x", {.dry_run = true, .caller = "test.dry"});
    EXPECT_TRUE(written.ok) << written.error;
    EXPECT_FALSE(Exists(target));
}

TEST_F(WriteServiceTest, BackupGoesToStateDirectory) {
    const std::string target = project_ + "/top.al";
    fpgalsp::platform::write_file_utf8(target, "old-content");
    const auto written =
        Write(project_, target, "new-content", {.backup = true, .caller = "test.backup"});
    EXPECT_TRUE(written.ok) << written.error;
    EXPECT_EQ(Read(target), "new-content");

    bool found_backup = false;
    std::error_code ec;
    for (const auto& entry : fs::recursive_directory_iterator(state_ + "/backup", ec)) {
        if (!entry.is_regular_file()) continue;
        if (Read(Slashes(entry.path().string())) == "old-content") found_backup = true;
    }
    EXPECT_TRUE(found_backup) << "备份必须落在 <state>/backup，而不是工程目录";
}

TEST_F(WriteServiceTest, RejectsUnknownRootAndTraversal) {
    std::string error;
    Root root = Root::kState;
    EXPECT_FALSE(Classify(project_, project_ + "/../outside.txt", &root, &error));
    EXPECT_FALSE(Classify(project_, "C:/Windows/win.ini", &root, &error));
}

TEST_F(WriteServiceTest, AppendLineOnlyForNonProjectFiles) {
    const auto ok =
        fpgalsp::platform::writes::AppendLine(project_, state_ + "/logs/t.log", "line-1", {});
    EXPECT_TRUE(ok.ok) << ok.error;
    EXPECT_NE(Read(state_ + "/logs/t.log").find("line-1"), std::string::npos);

    const auto rejected = fpgalsp::platform::writes::AppendLine(
        project_, project_ + "/top.al", "x", {});
    EXPECT_FALSE(rejected.ok);
}

// -----------------------------------------------------------------------------
// 0.25.0：目录 / 删除 / 改名，以及内存后端 + 指标
// -----------------------------------------------------------------------------

TEST_F(WriteServiceTest, EnsureDirRespectsRoots) {
    const auto state_dir_ok =
        fpgalsp::platform::writes::EnsureDir(project_, state_ + "/cache/aa", {.caller = "t.dir"});
    EXPECT_TRUE(state_dir_ok.ok) << state_dir_ok.error;
    EXPECT_TRUE(fs::is_directory(state_ + "/cache/aa"));

    // 工程目录本身（已存在）允许
    EXPECT_TRUE(fpgalsp::platform::writes::EnsureDir(project_, project_, {.caller = "t.dir"}).ok);
    // 工程内已存在的普通目录允许
    fs::create_directories(project_ + "/existing_dir");
    EXPECT_TRUE(fpgalsp::platform::writes::EnsureDir(project_, project_ + "/existing_dir",
                                                     {.caller = "t.dir"})
                    .ok);
    // 未登记的工程目录拒绝新建
    EXPECT_FALSE(fpgalsp::platform::writes::EnsureDir(project_, project_ + "/new_dir",
                                                      {.caller = "t.dir"})
                     .ok);
    EXPECT_FALSE(fs::exists(project_ + "/new_dir"));
    // chip_debugger/ 是登记过的生成目录：允许创建（首次写 user.mdn 需要）
    fs::remove_all(project_ + "/chip_debugger");
    EXPECT_TRUE(fpgalsp::platform::writes::EnsureDir(project_, project_ + "/chip_debugger",
                                                     {.caller = "t.dir"})
                    .ok);
    EXPECT_TRUE(fs::is_directory(project_ + "/chip_debugger"));
}

TEST_F(WriteServiceTest, RemoveOnlyOutsideProject) {
    const std::string state_file = state_ + "/cache/x.json";
    ASSERT_TRUE(Write(project_, state_file, "x", {.caller = "t"}).ok);
    EXPECT_TRUE(fpgalsp::platform::writes::Remove(project_, state_file, false).ok);
    EXPECT_FALSE(fs::exists(state_file));

    // 用户工程文件（.al）拒绝删除
    fpgalsp::platform::write_file_utf8(project_ + "/top.al", "<Project/>");
    EXPECT_FALSE(fpgalsp::platform::writes::Remove(project_, project_ + "/top.al", false).ok);
    EXPECT_TRUE(fs::exists(project_ + "/top.al"));
    // chip_debugger/*.cfg（我们/TD 生成的配置）允许删除
    fs::create_directories(project_ + "/chip_debugger");
    fpgalsp::platform::write_file_utf8(project_ + "/chip_debugger/user.cfg", "cfg");
    EXPECT_TRUE(fpgalsp::platform::writes::Remove(project_, project_ + "/chip_debugger/user.cfg",
                                                  false)
                    .ok);
    EXPECT_FALSE(fs::exists(project_ + "/chip_debugger/user.cfg"));
}

TEST_F(WriteServiceTest, RenameWithinRootAndForce) {
    const std::string from = state_ + "/cache/a.json";
    const std::string to = state_ + "/cache/b.json";
    ASSERT_TRUE(Write(project_, from, "a", {.caller = "t"}).ok);
    ASSERT_TRUE(Write(project_, to, "b", {.caller = "t"}).ok);

    EXPECT_FALSE(fpgalsp::platform::writes::Rename(project_, from, to, {}).ok)
        << "目标已存在时必须 force=true";
    EXPECT_TRUE(fpgalsp::platform::writes::Rename(project_, from, to, {.force = true}).ok);
    EXPECT_EQ(Read(to), "a");

    // 跨 root 拒绝
    EXPECT_FALSE(fpgalsp::platform::writes::Rename(project_, to, project_ + "/prj_Runs/syn_1/x",
                                                   {.force = true})
                     .ok);
}

TEST_F(WriteServiceTest, MetricsCountWritesAndDenials) {
    fpgalsp::platform::writes::ResetMetricsForTest();
    ASSERT_TRUE(Write(project_, state_ + "/cache/m.json", "abc", {.caller = "t"}).ok);
    (void)Write(project_, project_ + "/unregistered.v", "x", {.caller = "t"});
    const fpgalsp::platform::writes::Metrics metrics =
        fpgalsp::platform::writes::SnapshotMetrics();
    EXPECT_GE(metrics.writes_ok, 1u);
    EXPECT_GE(metrics.bytes_written, 3u);
    EXPECT_GE(metrics.denied, 1u);
}

TEST_F(WriteServiceTest, MemoryBackendKeepsDiskUntouched) {
    const std::string target = state_ + "/cache/mem.json";
    fpgalsp::platform::writes::SetBackendForTest(fpgalsp::platform::writes::MakeMemoryBackend());
    const auto written = Write(project_, target, "in-memory", {.caller = "t.memory"});
    fpgalsp::platform::writes::ResetBackendForTest();
    EXPECT_TRUE(written.ok) << written.error;
    EXPECT_FALSE(fs::exists(target)) << "内存后端不应落盘";
    // 恢复磁盘后端后仍然可写
    const auto again = Write(project_, target, "on-disk", {.caller = "t.disk"});
    EXPECT_TRUE(again.ok) << again.error;
    EXPECT_EQ(Read(target), "on-disk");
}


TEST_F(WriteServiceTest, CopyAcrossRootsAndIntoRegisteredProjectDirs) {
    const std::string src = state_ + "/cache/src.txt";
    ASSERT_TRUE(Write(project_, src, "payload", {.caller = "t"}).ok);
    const std::string dst = state_ + "/cache/dst.txt";
    ASSERT_TRUE(fpgalsp::platform::writes::Copy(project_, src, dst, {}).ok);
    EXPECT_EQ(Read(dst), "payload");

    // 工程 -> 状态（备份语义）
    fpgalsp::platform::write_file_utf8(project_ + "/chip_debugger/user.cfg", "cfg-data");
    const std::string backup = state_ + "/probe/user.cfg.bak";
    ASSERT_TRUE(fpgalsp::platform::writes::Copy(project_,
                                                project_ + "/chip_debugger/user.cfg", backup, {})
                    .ok);
    EXPECT_EQ(Read(backup), "cfg-data");

    // 工程 -> 工程内登记目录（<al>/log/）允许；普通工程目录拒绝
    fs::create_directories(project_ + "/log");
    ASSERT_TRUE(fpgalsp::platform::writes::Copy(project_, project_ + "/chip_debugger/user.cfg",
                                                project_ + "/log/td_x.log", {})
                    .ok);
    EXPECT_TRUE(fs::exists(project_ + "/log/td_x.log"));
    fs::create_directories(project_ + "/whatever");
    EXPECT_FALSE(fpgalsp::platform::writes::Copy(project_, project_ + "/chip_debugger/user.cfg",
                                                 project_ + "/whatever/x.log", {})
                     .ok);
}

// P2（2026-11-22 性能审计）：state_dir 被 memoize 之后，**策略不能退化**。
// 这段刻意在同一个 project_dir 上连续做"允许 -> 拒绝 -> 拒绝 -> 允许"，
// 确保缓存的 state/project/temp root 不会把越界路径或工程内 `.fpgalsp` 放行。
TEST_F(WriteServiceTest, CachedStateDirKeepsPolicyDenials) {
    // 第一次：合法状态目录写（触发并填充 state_dir 缓存）
    const std::string ok_target = state_ + "/cache/first.json";
    ASSERT_TRUE(Write(project_, ok_target, "{\"a\":1}", {.caller = "test.cache"}).ok);
    // 越界：工程目录之外、也不在任何允许 root 下 -> 必须仍然拒绝
    std::string error;
    Root root = Root::kState;
    EXPECT_FALSE(Classify(project_, base_ + "/outside/x.txt", &root, &error));
    EXPECT_FALSE(Write(project_, base_ + "/outside/x.txt", "x", {.caller = "test.cache"}).ok);
    // 工程内 `.fpgalsp` 段 -> 必须仍然拒绝（与 state 目录缓存无关）
    EXPECT_FALSE(Classify(project_, project_ + "/.fpgalsp/cache/x.json", &root, &error));
    EXPECT_NE(error.find(".fpgalsp"), std::string::npos) << error;
    // 第二次合法写仍然成功（缓存没有把状态目录判错）
    const std::string again = state_ + "/cache/second.json";
    const auto second = Write(project_, again, "{\"b\":2}", {.caller = "test.cache"});
    EXPECT_TRUE(second.ok) << second.error;
    EXPECT_EQ(second.root, Root::kState);
    EXPECT_EQ(Read(again), "{\"b\":2}");
}


// =============================================================================
//  A-3 / A-4：never_throw.h —— 显式忽略与吞异常边界
// =============================================================================
//  `[[nodiscard]] Result` 让"忘记处理写入失败"在编译期报（这条无法在运行期测），
//  这里钉住配套的两个运行时契约：IgnoreResult 接受 Result 且自身不抛；
//  NeverThrow 把异常挡在边界内、保留 noexcept，并不把异常变成"崩溃"。
TEST(NeverThrow, IgnoreResultAcceptsResultWithoutThrowing) {
    using fpgalsp::platform::IgnoreResult;
    fpgalsp::platform::writes::Result ok;
    ok.ok = true;
    ok.path = "x";
    EXPECT_NO_THROW(IgnoreResult(ok));

    fpgalsp::platform::writes::Result failed;
    failed.ok = false;
    failed.path = "C:/tmp/x";
    failed.error = "policy denied";
    EXPECT_NO_THROW(IgnoreResult(failed));
    // 右值同样可用（调用点普遍是 IgnoreResult(writes::EnsureDir(...)) 的写法）
    EXPECT_NO_THROW(IgnoreResult(fpgalsp::platform::writes::Result{}));
}

TEST(NeverThrow, SwallowsExceptionsAndKeepsNoexceptContract) {
    using fpgalsp::platform::NeverThrow;
    bool ran = false;
    EXPECT_NO_THROW(NeverThrow([&] { ran = true; }, "test.ok"));
    EXPECT_TRUE(ran);
    ran = false;
    EXPECT_NO_THROW(NeverThrow(
        [&] {
            ran = true;
            throw std::runtime_error("cache corrupted");
        },
        "test.analysis_cache"));
    EXPECT_TRUE(ran) << "边界必须执行完函数体（不是提前 return）";
    EXPECT_NO_THROW(NeverThrow([] { throw 42; }, "test.unknown"));  // 非 std::exception 也吞
    static_assert(noexcept(NeverThrow([] {})), "NeverThrow 必须是 noexcept（保持原函数契约）");
}

}  // namespace

// =============================================================================
//  原子写的失败语义（评审 P0：这是数据丢失级缺口，此前零覆盖）
// =============================================================================
//  为什么重要：真实写盘走 temp + rename，任何一步失败都**不能**动到目标文件。
//  如果实现退化成 truncate-then-write（或用 ofstream 直接打开目标），磁盘满/写一半
//  失败就会把用户的 user.mdn / .al 变成 0 字节 —— 而现有测试全绿。
//  这三条用例用注入失败的 Backend 把契约钉死。
// -----------------------------------------------------------------------------

namespace {

// 可控失败的写后端：包一层 MemoryBackend，按需让 WriteFile / Rename 失败，
// 同时记录调用序列，便于断言"失败后目标没被碰过"。
class FlakyBackend final : public fpgalsp::platform::writes::Backend {
public:
    std::map<std::string, std::string> files;
    bool fail_write = false;
    int rename_failures_left = 0;
    std::vector<std::string> renames;

    bool WriteFile(const std::string& path, std::string_view bytes) override {
        if (fail_write) return false;
        files[path] = std::string(bytes);
        return true;
    }
    bool AppendFile(const std::string& path, std::string_view bytes) override {
        files[path] += std::string(bytes);
        return true;
    }
    bool EnsureDir(const std::string&) override { return true; }
    bool Remove(const std::string& path, bool) override {
        files.erase(path);
        return true;
    }
    bool Rename(const std::string& from, const std::string& to) override {
        renames.push_back(from + " -> " + to);
        if (rename_failures_left > 0) {
            --rename_failures_left;
            return false;
        }
        const auto it = files.find(from);
        if (it == files.end()) return false;
        files[to] = it->second;
        files.erase(it);
        return true;
    }
    bool CopyTo(const std::string& from, const std::string& to) override {
        const auto it = files.find(from);
        if (it == files.end()) return false;
        files[to] = it->second;
        return true;
    }
    bool Exists(const std::string& path) override {
        return files.contains(path);
    }
};

}  // namespace

TEST_F(WriteServiceTest, AtomicWriteFailureKeepsTargetBytesIntact) {
    auto backend = std::make_unique<FlakyBackend>();
    FlakyBackend* raw = backend.get();
    fpgalsp::platform::writes::SetBackendForTest(std::move(backend));

    const std::string target = "C:/proj/chip_debugger/user.mdn";
    raw->files[target] = "mark_debug { a[0] }";  // 既有内容

    // 写 temp 就失败（模拟磁盘满 / 权限不足）
    raw->fail_write = true;
    const auto result = fpgalsp::platform::writes::Write(
        project_, target, "mark_debug { b[9] }", {.caller = "t.atomic"});

    EXPECT_FALSE(result.ok) << "写失败必须报错，不能静默成功";
    EXPECT_FALSE(result.error.empty()) << "必须给出失败原因";
    // 核心断言：目标文件**逐字节**保持原样
    ASSERT_TRUE(raw->files.contains(target)) << "目标文件不能被删掉";
    EXPECT_EQ(raw->files[target], "mark_debug { a[0] }")
        << "原子写失败后目标内容必须原封不动（数据丢失级契约）";
    // 不能留下临时文件
    for (const auto& [path, _] : raw->files) {
        EXPECT_EQ(path.find(".tmp-"), std::string::npos)
            << "失败后不得残留临时文件: " << path;
    }
    fpgalsp::platform::writes::ResetBackendForTest();
}

TEST_F(WriteServiceTest, AtomicWriteRenameExhaustionKeepsTargetAndCleansTemp) {
    auto backend = std::make_unique<FlakyBackend>();
    FlakyBackend* raw = backend.get();
    fpgalsp::platform::writes::SetBackendForTest(std::move(backend));

    // 必须落在合法 root（state_）内，否则写服务在策略层就拒绝，走不到 AtomicWrite。
    const std::string target = state_ + "/cache/atomic.mdn";
    raw->files[target] = "ORIGINAL";

    // temp 写成功，但 rename 三次全失败（真实场景：杀软/编辑器占着句柄）
    raw->rename_failures_left = 3;
    const auto result = fpgalsp::platform::writes::Write(
        project_, target, "NEW", {.caller = "t.atomic"});

    EXPECT_FALSE(result.ok);
    ASSERT_TRUE(raw->files.contains(target));
    EXPECT_EQ(raw->files[target], "ORIGINAL")
        << "rename 全失败后目标必须是原内容，不能是半截或空文件";
    EXPECT_EQ(raw->renames.size(), 3u) << "应当重试 3 次";
    for (const auto& [path, _] : raw->files) {
        EXPECT_EQ(path.find(".tmp-"), std::string::npos)
            << "重试耗尽后必须清掉临时文件: " << path;
    }
    fpgalsp::platform::writes::ResetBackendForTest();
}

TEST_F(WriteServiceTest, AtomicWriteRenameRetrySucceedsAfterTransientFailure) {
    auto backend = std::make_unique<FlakyBackend>();
    FlakyBackend* raw = backend.get();
    fpgalsp::platform::writes::SetBackendForTest(std::move(backend));

    const std::string target = state_ + "/cache/atomic.mdn";
    raw->files[target] = "OLD";
    raw->rename_failures_left = 1;  // 第一次失败，第二次成功

    const auto result = fpgalsp::platform::writes::Write(
        project_, target, "NEW", {.caller = "t.atomic"});

    EXPECT_TRUE(result.ok) << "重试应当把瞬时失败救回来";
    EXPECT_EQ(raw->files[target], "NEW");
    EXPECT_EQ(raw->renames.size(), 2u);
    fpgalsp::platform::writes::ResetBackendForTest();
}
