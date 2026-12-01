// =============================================================================
//  src/server/features.h —— 符号类查询的**唯一实现**（LSP handler 与 MCP 工具共用）
// =============================================================================
//  为什么要有这一层：
//    * LSP handler（textDocument/documentSymbol 等）需要它
//    * MCP 工具（task-18 阶段二 A）也需要同样的东西
//    如果两边各写一份"索引 -> JSON"的转换，**迟早漂移**（字段名/边界条件/kind 编号）。
//    所以把纯转换函数抽到这里，两边只负责"怎么拿到 index"（缓冲区优先 vs 磁盘）。
//
//  分层：
//    src/hdl    —— 词法/结构解析 + 索引（不认识 LSP 也不认识 JSON 契约）
//    features.h —— index -> LSP JSON 形状（**本层**；不持有任何状态）
//    lsp_server —— LSP 传输/线程/缓存；handler 只是 3 行包装
//
//  约定：
//    * 全部输入不可信：path/行列越界都返回空结果，不抛异常
//    * 返回的 JSON 已经是协议要求的最终形状（handler 不再加工）
// =============================================================================

#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "hdl/hdl_index.h"
#include "project/al_project.h"

namespace fpgalsp::server::features {

using Json = nlohmann::json;

// textDocument/documentSymbol
//   模块(kind 2) + 端口(8) + 参数(14) + 信号(13)
Json DocumentSymbols(const hdl::HdlIndex& index, std::string_view path);

// workspace/symbol（query 为空 = 全部；大小写不敏感子串）
//   P2-A：可选 `(offset, limit)` 分页 —— 缺省（0, 0）= 全量，与旧行为逐字节相同，
//   LSP handler（客户端不分页）继续走缺省。limit == 0 表示"到结尾"。
//   窗口作用在**与全量完全相同的顺序**上，返回的仍是 LSP 形状的数组（只是这一段）。
Json WorkspaceSymbols(const hdl::HdlIndex& index, std::string_view query,
                      std::size_t offset = 0, std::size_t limit = 0);

// textDocument/definition（返回 Location 或 null）
Json Definition(const hdl::HdlIndex& index, std::string_view path, int line, int character);

// textDocument/hover（返回 Hover 或 null）
Json Hover(const hdl::HdlIndex& index, std::string_view path, int line, int character);

// textDocument/references
Json References(const hdl::HdlIndex& index, std::string_view path, int line, int character,
                bool include_declaration);

// textDocument/inlayHint（例化名后 `: 模块名`）
Json InlayHints(const hdl::HdlIndex& index, std::string_view path);

// textDocument/completion
//   text 是**当前文档内容**（缓冲区优先），用于判断"光标是否在行首"与缩进/实例名避让。
Json Completion(const hdl::HdlIndex& index, std::string_view path, std::string_view text,
                int line, int character);

// completion 的**唯一实现**，返回紧凑 JSON 的 result 片段
// （`{"isIncomplete":false,"items":[...]}`）。
//
// 为什么要这个重载：completion 一次要返回 800+ 同构条目，走 Json DOM 建数组的成本
// （每个 object 3–5 次堆分配、共约 4000–5000 次 malloc/free）占了整个 handler 的
// 绝大部分。这里改成"模块动态生成 + 745/48 条常量用预序列化片段做字符串拼接"，
// 结果交给 HandlerResult::OkRaw → WriteRawMessage 直写帧，完全不碰 Json DOM。
//
// 这是 completion 的**唯一生产者**：`Completion()`（MCP 用的 Json 形态）现在只是
// `Json::parse(CompletionBody(...))` 的薄包装，不存在第二份实现。
std::string CompletionBody(const hdl::HdlIndex& index, std::string_view path,
                           std::string_view text, int line, int character);

// B-B2：把 timing 路径的 begin_at/end_at 解析到源码（就地修改传入的 JSON 副本）。
// 之前 reports 层恒 resolved=false、reason="hdl-index-unavailable"（那层拿不到索引），
// 导致插件的"时序点跳源码"是死链接。这里在服务端注入索引后重算，并把
// timing.begin_end_resolved 的解析数一起更新。
// B-B4：把报告里的 HDL 路径（"a/b/reg_x" 或 "u_cell"）解析成源码位置。
// 与 B-B2 的时序端点同一套下钻规则：逐级当实例名找，最后一级当信号/端口找。
struct SourceLocation {
    std::string file;   // uri
    int line = 0;
    int character = 0;
    std::string module;
};
std::optional<SourceLocation> ResolveHdlPath(const hdl::HdlIndex& index,
                                             const project::Project& project,
                                             std::string_view path);

// B-B10：testbench 骨架。用 HDL 索引里的端口表生成可编译的 TB，
// 并用 hdl::ParseVerilog 自检（我们的解析器内部就是 Verible 词法 + 结构识别）。
// 返回 {ok, module, text, clock, reset, warnings[], parseErrors[]}。
Json TestbenchSkeleton(const hdl::HdlIndex& index, const project::Project& project,
                       std::string_view module, std::string_view clock,
                       std::string_view reset);

// B-B7：把面积报告里的模块（area.modules）解析到源码定义位置。
// 面积热点"跳到源码"依赖它；模块名不在索引里时 resolved=false 并给出 reason。
void ResolveAreaModules(const hdl::HdlIndex& index, const project::Project& project,
                        Json& data);

void ResolveTimingEndpoints(const hdl::HdlIndex& index, const project::Project& project,
                            Json& data);

// fpgaLsp/moduleChildren（P-C2）：只回 parent 的直接子节点（带 hasChildren，不带 children），
// offset/limit 分页。parent 为空时用 project.top。
Json ModuleChildren(const hdl::HdlIndex& index, const project::Project& project,
                    std::string_view module, int offset, int limit, bool include_primitives);

// fpgaLsp/moduleTree（root=project.top；IP/VHDL 在索引里 -> 非黑盒）
Json ModuleTree(const hdl::HdlIndex& index, const project::Project& project,
                bool include_primitives);

}  // namespace fpgalsp::server::features