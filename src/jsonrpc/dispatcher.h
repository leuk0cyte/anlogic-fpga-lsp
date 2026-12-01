// =============================================================================
//  src/jsonrpc/dispatcher.h —— 方法名 -> handler 注册表 + 同步 dispatch
// =============================================================================
//  对应参考实现：Y:\fpga-lsp\fpgalsp\lsp.py :: Server._dispatch
//
//  关键契约：
//   * handler 抛异常 **不能** 杀死进程：捕获后转成 -32603 响应并记日志。
//   * notification（无 id）不产生任何响应，但 handler 照常执行。
//   * "$/" 前缀（LSP 自定义方法）静默忽略，不回错误。
//   * "exit" 由调用方（serve 循环）处理，Dispatcher 只做通用分派。
// =============================================================================

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jsonrpc/json_util.h"
#include "jsonrpc/transport.h"

namespace fpgalsp::jsonrpc {

// handler 的返回值：要么是 result，要么是显式的 JSON-RPC error。
struct HandlerResult {
    bool is_error = false;
    Json result;
    int error_code = 0;
    std::string error_message;
    Json error_data;

    // 已经是序列化好的紧凑 JSON result 片段（非空时**优先于** result 使用）。
    //
    // 用于跳过大体积的同构响应再走一遍 Json DOM：调用方（如 completion）
    // 直接拼出 result 的文本，由传输层 WriteRawMessage 原样写帧。
    // 语义等价性由调用方保证（见 features::CompletionBody 与它的对照单测）。
    std::string raw_result_body;

    static HandlerResult Ok(Json value = Json()) {
        HandlerResult r;
        r.result = std::move(value);
        return r;
    }
    // 用预序列化的 result 片段构造成功响应（跳过 Json DOM）。
    static HandlerResult OkRaw(std::string raw_body) {
        HandlerResult r;
        r.raw_result_body = std::move(raw_body);
        return r;
    }
    static HandlerResult Error(int code, std::string message, Json data = Json()) {
        HandlerResult r;
        r.is_error = true;
        r.error_code = code;
        r.error_message = std::move(message);
        r.error_data = std::move(data);
        return r;
    }
};

using Handler = std::function<HandlerResult(const Json& params)>;

// 一条消息被处理后的产出
struct DispatchOutcome {
    // 是否有响应要写回（notification 不产生响应）
    // 其中可能的响应由 dispatcher 内部直接通过 transport 写出。
};

class Dispatcher {
public:
    explicit Dispatcher(TransportBaseCommon& transport);

    // 注册/覆盖一个方法。
    void Register(std::string method, Handler handler);

    // 是否已注册
    [[nodiscard]] bool Has(std::string_view method) const;

    // 已注册方法名（测试与 tools/list 用）
    [[nodiscard]] std::vector<std::string> Methods() const;

    // 设置一个「未知方法」的回退 handler（MCP 需要返回 tools/list 等固定集合时用）。
    void SetFallback(Handler handler);

    // 处理一条已解析的消息；把响应（如果有）写到 transport。
    // 返回值表示这条消息是否产生了响应。
    // never-raise：内部吞掉 handler 的所有异常。
    bool Dispatch(const Json& message);

    // 直接调用已注册的 handler（不写 transport、不捕获异常）。
    // 供异步调度器在 worker 线程里复用同一份 handler 表。
    // 方法未注册时返回 nullopt；异常原样抛出，由调用方转 JSON-RPC error。
    [[nodiscard]] std::optional<HandlerResult> Invoke(std::string_view method, const Json& params) const;

    // 处理一条无法解析的帧：回 -32700 ParseError（id 为 null）。
    void SendParseError(std::string_view detail = {});

private:
    TransportBaseCommon& transport_;
    std::vector<std::pair<std::string, Handler>> handlers_;
    std::optional<Handler> fallback_;
};

}  // namespace fpgalsp::jsonrpc