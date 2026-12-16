// =============================================================================
//  tests/unit/verible_style_test.cpp —— formatter / lint 的 style flag 解析
// =============================================================================
//  回归背景（0.15.0 的真 bug）：
//    旧 Python 插件把排版风格写在 package.json 的 `fpgaLsp.verible.args` 默认值里
//    （160 列 / **4 空格缩进** / 一批 alignment=align）。C++ 重写时服务端把
//    indentation_spaces 写死成 Verible 默认的 2，并且**从不读取**客户端发来的
//    `veribleArgs` / `veribleLintArgs`，结果"格式化一次整份工程从 4 空格变 2 空格"。
//
//  本文件盯三件事：
//    1) 默认 style 必须与旧插件默认值一致（缩进 4）；
//    2) 客户端给的 flag 必须真的生效（含两段式 "--flag value"）；
//    3) 认不出/取值非法的 flag 行为要明确（忽略 vs 失败）。
// =============================================================================

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "server/lsp_server.h"
#include "verible_bridge/format_text.h"
#include "verible_bridge/lint_text.h"

namespace {

using fpgalsp::verible_bridge::FormatOptions;
using fpgalsp::verible_bridge::FormatResult;
using fpgalsp::verible_bridge::FormatText;
using fpgalsp::verible_bridge::LintResult;
using fpgalsp::verible_bridge::LintText;

bool Has(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

int CountLines(const std::string& text) {
    return static_cast<int>(std::count(text.begin(), text.end(), '\n'));
}

// 需要被重新缩进的嵌套块（输入故意不缩进，formatter 一定会动它）
const char* kNested =
    "module m;\n"
    "always @(posedge clk) begin\n"
    "if (a) begin\n"
    "b <= c;\n"
    "end\n"
    "end\n"
    "endmodule\n";

// 120 列 / 200 列的行（line-length 阈值两侧）
std::string LongLine(int payload) {
    return "module m;\n  wire " + std::string(static_cast<std::size_t>(payload), 'a') +
           ";\nendmodule\n";
}

std::vector<std::string> Flags(std::initializer_list<const char*> flags) {
    std::vector<std::string> out;
    for (const char* flag : flags) out.emplace_back(flag);
    return out;
}

}  // namespace

// -----------------------------------------------------------------------------
// 1. 默认值 = 旧插件 package.json 的默认值
// -----------------------------------------------------------------------------
TEST(VeribleStyle, DefaultFlagsMatchOldPluginConfig) {
    // 服务端内置的默认排版风格（= 旧 Python 插件 `fpgaLsp.verible.args` 的默认值）。
    // 插件 package.json 里还有一份同样的列表（VS Code 启动后端时发过来覆盖这份），
    // 两者的一致性由下面的 PluginDefaultsMirrorServerDefaults 守着。
    // 这里逐条比对而不是"包含三条"，否则删一条 alignment 也没人发现。
    const std::vector<std::string> expected = {
        "--column_limit=160",
        "--indentation_spaces=4",
        "--wrap_spaces=4",
        "--try_wrap_long_lines=true",
        "--assignment_statement_alignment=align",
        "--case_items_alignment=align",
        "--distribution_items_alignment=align",
        "--enum_assignment_statement_alignment=align",
        "--module_net_variable_alignment=align",
        "--class_member_variable_alignment=align",
        "--struct_union_members_alignment=align",
        "--parameter_declaration_alignment=align",
        "--port_declarations_alignment=align",
        "--formal_parameters_alignment=align",
        "--named_parameter_alignment=align",
        "--named_port_alignment=align",
        "--port_declarations_right_align_packed_dimensions=true",
        "--port_declarations_right_align_unpacked_dimensions=true",
        "--formal_parameters_indentation=indent",
        "--named_parameter_indentation=indent",
        "--named_port_indentation=indent",
        "--port_declarations_indentation=indent",
        "--alignment_group_boundary=blank-lines-and-separator-comments",
    };
    EXPECT_EQ(fpgalsp::verible_bridge::DefaultStyleFlags(), expected)
        << "默认 style 必须与旧 Python 插件 fpgaLsp.verible.args 的默认值逐条一致";
}

TEST(VeribleStyle, PluginDefaultsMirrorServerDefaults) {
    // 默认值**有意存在两处**：
    //   * 服务端内置（DefaultStyleFlags / DefaultLintFlags）—— MCP、裸 LSP、
    //     或客户端不发配置时用；
    //   * 插件 package.json —— VS Code 启动后端时作为初始化选项发过来，**替换**内置值。
    // 两份一旦漂移，就是"编辑器里显示的设置与实际格式化结果不同"这类最难查的 bug
    // （0.15.0 那次 4 空格变 2 空格正是这么来的），所以这里直接读清单比对。
    const std::string path =
        std::string(FPGA_LSP_SOURCE_DIR) + "/vscode-extension/package.json";
    std::ifstream stream(path, std::ios::binary);
    ASSERT_TRUE(stream.good()) << "读不到插件清单：" << path;

    nlohmann::json manifest;
    ASSERT_NO_THROW(manifest = nlohmann::json::parse(stream))
        << "插件清单不是合法 JSON：" << path;

    const nlohmann::json& properties =
        manifest.at("contributes").at("configuration").at("properties");
    const auto read_default = [&properties](const char* key) {
        std::vector<std::string> flags;
        const nlohmann::json& node = properties.at(key).at("default");
        if (node.is_array()) {
            for (const nlohmann::json& item : node) {
                flags.push_back(item.get<std::string>());
            }
        }
        return flags;
    };

    EXPECT_EQ(read_default("fpgaLsp.verible.args"),
              fpgalsp::verible_bridge::DefaultStyleFlags())
        << "插件 package.json 的 fpgaLsp.verible.args 默认值必须与服务端 "
           "DefaultStyleFlags() 逐条一致（否则 VS Code 一启动就把服务端默认改掉）";
    EXPECT_EQ(read_default("fpgaLsp.verible.lintArgs"),
              fpgalsp::verible_bridge::DefaultLintFlags())
        << "插件 package.json 的 fpgaLsp.verible.lintArgs 默认值必须与服务端 "
           "DefaultLintFlags() 逐条一致";
}

TEST(VeribleStyle, DefaultIndentationIsFourSpaces) {
    const FormatResult formatted = FormatText(kNested, "m.v");
    ASSERT_TRUE(formatted.ok) << formatted.error;
    EXPECT_TRUE(Has(formatted.text, "\n    always @(posedge clk) begin"))
        << "模块体内缩进应为 4 空格，实际：\n"
        << formatted.text;
    EXPECT_TRUE(Has(formatted.text, "\n        if (a) begin"))
        << "第二层缩进应为 8 空格，实际：\n"
        << formatted.text;
}

TEST(VeribleStyle, DefaultLintFlagsKeepLineLengthAt160) {
    const std::vector<std::string> flags = fpgalsp::verible_bridge::DefaultLintFlags();
    ASSERT_FALSE(flags.empty());
    EXPECT_NE(std::find(flags.begin(), flags.end(), "--rules=+line-length=length:160"),
              flags.end());
}

// -----------------------------------------------------------------------------
// 2. 客户端 flag 必须生效
// -----------------------------------------------------------------------------
TEST(VeribleStyle, ExplicitIndentationOverridesDefault) {
    FormatOptions options;
    options.style_flags = Flags({"--indentation_spaces=2"});
    const FormatResult formatted = FormatText(kNested, "m.v", options);
    ASSERT_TRUE(formatted.ok) << formatted.error;
    EXPECT_TRUE(Has(formatted.text, "\n  always @(posedge clk) begin")) << formatted.text;
    EXPECT_TRUE(Has(formatted.text, "\n    if (a) begin")) << formatted.text;
}

TEST(VeribleStyle, TwoTokenFlagFormIsAccepted) {
    // absl CLI 也接受 "--flag value"；旧插件的 args 是数组，用户很容易这么写
    FormatOptions options;
    options.style_flags = {"--indentation_spaces", "2"};
    const FormatResult formatted = FormatText(kNested, "m.v", options);
    ASSERT_TRUE(formatted.ok) << formatted.error;
    EXPECT_TRUE(Has(formatted.text, "\n  always @(posedge clk) begin")) << formatted.text;
}

TEST(VeribleStyle, UserListReplacesBuiltInDefaults) {
    // "整体替换"是刻意保留的语义（2026-11-20 拍板）：用户写了非空数组就完全接管，
    // 没写的字段回落到 Verible 原生默认（缩进 2 / 对齐 infer），而不是继续沿用 4。
    // 这条用例把这个契约钉住，免得以后有人"顺手改成合并"引发静默行为变化。
    FormatOptions options;
    options.style_flags = Flags({"--column_limit=120"});
    const FormatResult formatted = FormatText(kNested, "m.v", options);
    ASSERT_TRUE(formatted.ok) << formatted.error;
    EXPECT_TRUE(Has(formatted.text, "\n  always @(posedge clk) begin"))
        << "只写 --column_limit 时缩进应回落到 Verible 默认的 2 空格\n"
        << formatted.text;
}

TEST(VeribleStyle, ColumnLimitIsHonored) {
    const std::string text = LongLine(120);  // 122 列
    const FormatResult wide = FormatText(text, "m.v");  // 默认 160：一行放得下
    ASSERT_TRUE(wide.ok) << wide.error;

    FormatOptions narrow_options;
    narrow_options.style_flags = Flags({"--column_limit=80", "--try_wrap_long_lines=true"});
    const FormatResult narrow = FormatText(text, "m.v", narrow_options);
    ASSERT_TRUE(narrow.ok) << narrow.error;

    EXPECT_LT(CountLines(wide.text), CountLines(narrow.text))
        << "收紧列宽必须把长行折断：\n"
        << narrow.text;
}

// -----------------------------------------------------------------------------
// 3. 认不出 / 取值非法的 flag
// -----------------------------------------------------------------------------
TEST(VeribleStyle, UnknownFlagIsReportedButHarmless) {
    FormatOptions options;
    options.style_flags = Flags({"--indentation_spaces=4", "--brand_new_flag=42"});
    const FormatResult formatted = FormatText(kNested, "m.v", options);
    ASSERT_TRUE(formatted.ok) << "未知 flag 不应该让格式化整体失败";
    ASSERT_EQ(formatted.unknown_flags.size(), 1u);
    EXPECT_EQ(formatted.unknown_flags[0], "--brand_new_flag");
    // 认得的那个仍然生效
    EXPECT_TRUE(Has(formatted.text, "\n    always @(posedge clk) begin")) << formatted.text;
}

TEST(VeribleStyle, InvalidValueFailsInsteadOfSilentlyUsingWrongStyle) {
    FormatOptions options;
    options.style_flags = Flags({"--column_limit=abc"});
    const FormatResult formatted = FormatText(kNested, "m.v", options);
    EXPECT_FALSE(formatted.ok) << "取值非法必须失败，不能猜一个数就用";
    EXPECT_NE(formatted.error.find("column_limit"), std::string::npos) << formatted.error;
    EXPECT_EQ(formatted.text, std::string(kNested)) << "失败时返回原文";
}

// -----------------------------------------------------------------------------
// 4. lint 侧的 flag
// -----------------------------------------------------------------------------
TEST(VeribleLintFlags, DefaultThresholdIs160) {
    const LintResult at_120 = LintText(LongLine(106), "line_length.v");  // 约 120 列
    ASSERT_TRUE(at_120.ok) << at_120.error;
    for (const auto& diagnostic : at_120.diagnostics) {
        EXPECT_NE(diagnostic.rule, "line-length") << "120 列在 160 阈值下不该报";
    }

    const LintResult at_200 = LintText(LongLine(186), "line_length.v");  // 约 200 列
    ASSERT_TRUE(at_200.ok) << at_200.error;
    int long_lines = 0;
    for (const auto& diagnostic : at_200.diagnostics) {
        if (diagnostic.rule == "line-length") ++long_lines;
    }
    EXPECT_GE(long_lines, 1);
}

TEST(VeribleLintFlags, RulesFlagCanDisableARule) {
    const LintResult disabled =
        LintText(LongLine(186), "line_length.v", Flags({"--rules=-line-length"}));
    ASSERT_TRUE(disabled.ok) << disabled.error;
    for (const auto& diagnostic : disabled.diagnostics) {
        EXPECT_NE(diagnostic.rule, "line-length") << "--rules=-line-length 必须真的关掉它";
    }
}

TEST(VeribleLintFlags, RuleSetNoneProducesNoDiagnostics) {
    const LintResult result =
        LintText(LongLine(186), "line_length.v", Flags({"--ruleset=none"}));
    ASSERT_TRUE(result.ok) << result.error;
    EXPECT_TRUE(result.diagnostics.empty()) << "--ruleset=none 应该一条都不报";
}

TEST(VeribleLintFlags, UnknownFlagIsReportedButHarmless) {
    const LintResult result =
        LintText(LongLine(186), "line_length.v", Flags({"--brand_new_flag=1"}));
    ASSERT_TRUE(result.ok) << "未知 lint flag 不应该让 lint 整体失败";
    ASSERT_EQ(result.unknown_flags.size(), 1u);
    EXPECT_EQ(result.unknown_flags[0], "--brand_new_flag");
}

TEST(VeribleLintFlags, InvalidRuleNameFailsLoudly) {
    const LintResult result =
        LintText(LongLine(186), "line_length.v", Flags({"--rules=+no-such-rule"}));
    EXPECT_FALSE(result.ok) << "拼错规则名必须报错，而不是当作'没有告警'";
    EXPECT_FALSE(result.error.empty());
}

// -----------------------------------------------------------------------------
// 5. Settings：两种写法都要收（旧插件默认是字符串，服务端只认数组 -> 曾经被丢弃）
// -----------------------------------------------------------------------------
TEST(VeribleSettings, LintArgsAcceptArrayAndLegacyString) {
    using fpgalsp::server::Settings;

    Settings from_array;
    from_array.Update(nlohmann::json{
        {"fpgaLsp", {{"veribleLintArgs", {"--rules=+line-length=length:120"}}}}});
    ASSERT_EQ(from_array.verible_lint_args.size(), 1u);
    EXPECT_EQ(from_array.verible_lint_args[0], "--rules=+line-length=length:120");

    Settings from_string;  // 旧插件 package.json 的默认形状
    from_string.Update(nlohmann::json{{"fpgaLsp",
                                       {{"veribleLintArgs", "--rules=+line-length=length:140"}}}});
    ASSERT_EQ(from_string.verible_lint_args.size(), 1u);
    EXPECT_EQ(from_string.verible_lint_args[0], "--rules=+line-length=length:140");

    Settings from_nothing;
    from_nothing.Update(nlohmann::json{{"fpgaLsp", {{"tdCheckOnSave", false}}}});
    EXPECT_TRUE(from_nothing.verible_lint_args.empty())
        << "客户端没发 = 空，由桥回落 DefaultLintFlags()";
}

TEST(VeribleSettings, StyleArgsAreForwarded) {
    using fpgalsp::server::Settings;

    Settings settings;
    settings.Update(nlohmann::json{
        {"fpgaLsp", {{"veribleArgs", {"--indentation_spaces=4", "--column_limit=160"}}}}});
    ASSERT_EQ(settings.verible_args.size(), 2u);
    EXPECT_EQ(settings.verible_args[0], "--indentation_spaces=4");

    // 真的走一遍：设置里的 flag 必须改变格式化结果
    FormatOptions options;
    options.style_flags = settings.verible_args;
    const FormatResult formatted = FormatText(kNested, "m.v", options);
    ASSERT_TRUE(formatted.ok) << formatted.error;
    EXPECT_TRUE(Has(formatted.text, "\n    always @(posedge clk) begin")) << formatted.text;
}


// 回归（2026-12-16）：Verible 换行搜索耗尽（ResourceExhausted）时曾让**整份文件**放弃
// 格式化 —— LSP 返回空编辑，VS Code 里就是"右键格式化没反应"。
//
// 真实案例：某工程的 lpm_decode.v 里
//     assign { eq127, eq126, ..., eq0 } = enable ? tmp : 0;
// 128 路拼接让换行搜索耗尽 max_search_states（100k 不够；实测调到 3M 仍不够）。
// Verible 此时会返回 ResourceExhausted，但**已经把部分格式化结果写出来了**
// （formatter.cc: 允许继续 Emit 再返回非 ok 状态）。
//
// 现在：接受这份部分结果（ok=true + partial=true），文件其余分区照常格式化；
// 只有那个超大分区保留近似换行。下面用同形状的合成输入钉住行为。
TEST(VeribleStyle, PartialResultAcceptedWhenSearchLimitExhausted) {
    constexpr int kWidth = 128;
    std::string src = "module lpm_decode(\n\tinput enable,\n\tinput [6:0] data,\n\toutput ";
    for (int i = 0; i < kWidth; ++i) {
        if (i) src += ", ";
        src += "eq" + std::to_string(i);
    }
    src += "\n);\nassign {\n";
    for (int i = kWidth - 1; i >= 0; --i) {
        src += "        eq" + std::to_string(i) + (i ? ",\n" : "\n");
    }
    src += "} = enable ? tmp : 0;\nendmodule\n";

    // "eq1" 是 "eq127" 的子串 —— 名字后不能紧跟数字才算一次出现。
    const auto is_boundary = [](const std::string& text, std::size_t pos, std::size_t len) {
        const std::size_t end = pos + len;
        return end >= text.size() || !std::isdigit(static_cast<unsigned char>(text[end]));
    };
    const auto count_name = [&is_boundary](const std::string& text, const std::string& name) {
        int count = 0;
        for (std::size_t pos = text.find(name); pos != std::string::npos;
             pos = text.find(name, pos + 1)) {
            if (is_boundary(text, pos, name.size())) ++count;
        }
        return count;
    };
    const auto find_name = [&is_boundary](const std::string& text,
                                          const std::string& name) -> std::size_t {
        for (std::size_t pos = text.find(name); pos != std::string::npos;
             pos = text.find(name, pos + 1)) {
            if (is_boundary(text, pos, name.size())) return pos;
        }
        return std::string::npos;
    };

    const FormatResult formatted = FormatText(src, "lpm_decode.v");
    ASSERT_TRUE(formatted.ok) << "搜索耗尽不应让整份文件放弃格式化";
    EXPECT_TRUE(formatted.partial) << "应标记为部分格式化";
    EXPECT_NE(formatted.text, src) << "应产生格式化改动（缩进/换行被整理）";
    EXPECT_FALSE(formatted.error.empty()) << "保留 Verible 的原始 status message 供日志";

    // token 完整性：128 个 eq 名各恰好出现一次，且相对顺序不变。
    // 只看 assign { ... } = enable 这一段 —— 端口列表里每个名字也会出现一次。
    const std::size_t block_begin = formatted.text.find("assign {");
    const std::size_t block_end =
        block_begin == std::string::npos ? std::string::npos
                                         : formatted.text.find("= enable", block_begin);
    ASSERT_NE(block_begin, std::string::npos);
    ASSERT_NE(block_end, std::string::npos);
    const std::string block = formatted.text.substr(block_begin, block_end - block_begin);

    std::size_t previous = 0;
    for (int i = kWidth - 1; i >= 0; --i) {
        const std::string name = "eq" + std::to_string(i);
        EXPECT_EQ(count_name(block, name), 1) << name;
        const std::size_t pos = find_name(block, name);
        EXPECT_GE(pos, previous) << name << " 顺序被打乱";
        previous = pos;
    }

    // 幂等：对部分格式化结果再格式化一次，文本不再变化
    // （否则用户每次保存都会被改一点点）。
    const FormatResult again = FormatText(formatted.text, "lpm_decode.v");
    ASSERT_TRUE(again.ok);
    EXPECT_EQ(again.text, formatted.text) << "部分格式化结果应稳定";
}
