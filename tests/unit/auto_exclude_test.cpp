// =============================================================================
//  tests/unit/auto_exclude_test.cpp —— 刷新过期的 AutoExcluded 标记
// =============================================================================
//  回归背景（2026-12-16，Y:\corpus_zeta）：
//    .al 里 src/sub_check.v 带着 AutoExcluded="true"（GUI 自动排除的旧状态），
//    但 top.v:144 实际例化了 sub_check。TD GUI 打开工程会重新扫描引用关系并删掉
//    过期的标记；CLI 的 open_project 不做，于是 flow 的 syn_1 read_design 把
//    sub_check 当黑盒（HDL-8007 → PRJ-8806），flow 失败而 GUI 成功。
//
//  这里钉住：只有"模块能从 top 真实例化到达"的文件才解除排除；注释里的名字不算。
// =============================================================================

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "hdl/auto_exclude.h"
#include "project/al_project.h"

namespace {

namespace fs = std::filesystem;
using fpgalsp::hdl::AutoExcludeRefresh;
using fpgalsp::hdl::RefreshStaleAutoExcluded;
using fpgalsp::project::Project;

constexpr const char* kAutoExcludedLine =
    "        <Attr Name=\"AutoExcluded\" Val=\"true\"/>\n";

class AutoExcludeRefreshTest : public ::testing::Test {
protected:
    void SetUp() override {
        root_ = fs::temp_directory_path() / "fpgalsp_auto_exclude_test";
        std::error_code ec;
        fs::remove_all(root_, ec);
        fs::create_directories(root_);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    std::string Write(const std::string& rel, const std::string& content) const {
        const auto p = root_ / rel;
        fs::create_directories(p.parent_path());
        std::ofstream out(p, std::ios::binary);
        out << content;
        out.close();
        return p.string();
    }
    fs::path root_;
};

// .al：top 不排除；stale / deep / unused / legacy 都带过期的 AutoExcluded=true。
std::string MakeAl(const fs::path& root) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
           "<Project Version=\"3\" Minor=\"2\" Path=\"" + root.generic_string() + "\">\n"
           "  <Name>demo</Name>\n"
           "  <TOP_MODULE><MODULE>top</MODULE></TOP_MODULE>\n"
           "  <Source_Files>\n"
           "    <Verilog>\n"
           "      <File Path=\"src/top.v\"><FileInfo>\n"
           "        <Attr Name=\"UsedInSyn\" Val=\"true\"/>\n"
           "        <Attr Name=\"CompileOrder\" Val=\"1\"/>\n"
           "      </FileInfo></File>\n"
           "      <File Path=\"src/stale.v\"><FileInfo>\n"
           "        <Attr Name=\"AutoExcluded\" Val=\"true\"/>\n"
           "        <Attr Name=\"UsedInSyn\" Val=\"true\"/>\n"
           "        <Attr Name=\"CompileOrder\" Val=\"2\"/>\n"
           "      </FileInfo></File>\n"
           "      <File Path=\"src/deep.v\"><FileInfo>\n"
           "        <Attr Name=\"AutoExcluded\" Val=\"true\"/>\n"
           "        <Attr Name=\"CompileOrder\" Val=\"3\"/>\n"
           "      </FileInfo></File>\n"
           "      <File Path=\"src/unused.v\"><FileInfo>\n"
           "        <Attr Name=\"AutoExcluded\" Val=\"true\"/>\n"
           "        <Attr Name=\"CompileOrder\" Val=\"4\"/>\n"
           "      </FileInfo></File>\n"
           "      <File Path=\"src/legacy.v\"><FileInfo>\n"
           "        <Attr Name=\"AutoExcluded\" Val=\"true\"/>\n"
           "        <Attr Name=\"CompileOrder\" Val=\"5\"/>\n"
           "      </FileInfo></File>\n"
           "    </Verilog>\n"
           "  </Source_Files>\n"
           "</Project>\n";
}

TEST_F(AutoExcludeRefreshTest, ClearsOnlyReachableFiles) {
    Write("src/top.v",
          "module top;\n"
          "  stale u_stale();\n"
          "  // legacy u_legacy();\n"
          "endmodule\n");
    Write("src/stale.v",
          "module stale;\n"
          "  deep u_deep();\n"
          "endmodule\n");
    Write("src/deep.v", "module deep; endmodule\n");
    Write("src/unused.v", "module unused; endmodule\n");
    Write("src/legacy.v", "module legacy; endmodule\n");

    const std::string al = MakeAl(root_);
    const std::string al_path = Write("demo.al", al);
    const Project project = fpgalsp::project::ParseAl(al_path);

    const AutoExcludeRefresh refreshed = RefreshStaleAutoExcluded(project, al);
    ASSERT_TRUE(refreshed.changed);
    EXPECT_EQ(refreshed.unexcluded, (std::vector<std::string>{"src/stale.v", "src/deep.v"}))
        << "top 直接例化的 stale 与 stale 再例化的 deep 都可达；unused / 只在注释里的"
           "legacy 不可达";

    // 重新解析刷新后的文本：stale/deep 不再排除，其余两个仍排除。
    const Project after = fpgalsp::project::ParseAlText(al_path, refreshed.new_al_text);
    auto excluded_of = [&after](const std::string& needle) {
        for (const auto& f : after.files) {
            if (f.path.find(needle) != std::string::npos) return f.excluded;
        }
        return true;  // 没找到按排除算
    };
    EXPECT_FALSE(excluded_of("stale.v"));
    EXPECT_FALSE(excluded_of("deep.v"));
    EXPECT_TRUE(excluded_of("unused.v"));
    EXPECT_TRUE(excluded_of("legacy.v"));
    EXPECT_FALSE(excluded_of("top.v"));

    // 只删了对应文件的 AutoExcluded 行：整份文本恰好少了那两行，其它行逐字节不变。
    std::string expected = al;
    const auto drop_in_block = [](std::string& text, const std::string& path) {
        const std::string marker = "<File Path=\"" + path + "\"><FileInfo>\n";
        const std::size_t start = text.find(marker);
        if (start == std::string::npos) return;
        const std::size_t line_start = start + marker.size();
        const std::size_t line_end = text.find('\n', line_start) + 1;
        text.erase(line_start, line_end - line_start);
    };
    drop_in_block(expected, "src/stale.v");
    drop_in_block(expected, "src/deep.v");
    EXPECT_EQ(refreshed.new_al_text, expected);
}

TEST_F(AutoExcludeRefreshTest, NoExcludedFilesIsNoOp) {
    Write("src/top.v", "module top; endmodule\n");
    Write("src/stale.v", "module stale; endmodule\n");
    Write("src/deep.v", "module deep; endmodule\n");
    Write("src/unused.v", "module unused; endmodule\n");
    Write("src/legacy.v", "module legacy; endmodule\n");

    std::string al = MakeAl(root_);
    for (std::size_t p = al.find(kAutoExcludedLine); p != std::string::npos;
         p = al.find(kAutoExcludedLine)) {
        al.erase(p, std::string(kAutoExcludedLine).size());
    }
    const std::string al_path = Write("demo.al", al);
    const Project project = fpgalsp::project::ParseAl(al_path);
    const AutoExcludeRefresh refreshed = RefreshStaleAutoExcluded(project, al);
    EXPECT_FALSE(refreshed.changed);
    EXPECT_TRUE(refreshed.unexcluded.empty());
}

TEST_F(AutoExcludeRefreshTest, UnreachableStaleExcludedStaysUntouched) {
    Write("src/top.v", "module top; endmodule\n");
    Write("src/stale.v", "module stale; endmodule\n");
    Write("src/deep.v", "module deep; endmodule\n");
    Write("src/unused.v", "module unused; endmodule\n");
    Write("src/legacy.v", "module legacy; endmodule\n");
    const std::string al = MakeAl(root_);
    const std::string al_path = Write("demo.al", al);
    const Project project = fpgalsp::project::ParseAl(al_path);
    const AutoExcludeRefresh refreshed = RefreshStaleAutoExcluded(project, al);
    EXPECT_FALSE(refreshed.changed) << "没有任何 AutoExcluded 文件能从 top 到达：不改 .al";
    EXPECT_TRUE(refreshed.new_al_text.empty());
}

}  // namespace
