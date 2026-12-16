// 见 auto_exclude.h 的背景说明。

#include "hdl/auto_exclude.h"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "hdl/hdl_index.h"
#include "platform/path.h"
#include "platform/text.h"

namespace fpgalsp::hdl {
namespace {

namespace platform = fpgalsp::platform;

std::optional<std::string> LoadDiskFile(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

// 从 .al 文本里删掉指定 <File Path="..."> 块中的 <Attr Name="AutoExcluded" .../>
// 行；其它行（含行尾）逐字节保持。
std::string ClearAutoExcludedLines(std::string_view text,
                                   const std::unordered_set<std::string>& rel_keys) {
    std::string out;
    out.reserve(text.size());
    bool in_target = false;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::size_t nl = text.find('\n', i);
        const std::size_t end = (nl == std::string_view::npos) ? text.size() : nl + 1;
        const std::string_view line = text.substr(i, end - i);

        constexpr std::string_view kFilePrefix = "<File Path=\"";
        const std::size_t fp = line.find(kFilePrefix);
        if (fp != std::string_view::npos) {
            const std::size_t q1 = fp + kFilePrefix.size();
            const std::size_t q2 = line.find('"', q1);
            if (q2 != std::string_view::npos) {
                const std::string rel = platform::LowerAscii(line.substr(q1, q2 - q1));
                const bool self_closing = line.find("/>", q2) != std::string_view::npos;
                in_target = !self_closing && rel_keys.contains(rel);
            } else {
                in_target = false;
            }
        } else if (in_target && line.find("</File>") != std::string_view::npos) {
            in_target = false;
        }

        const bool drop = in_target && line.find("<Attr") != std::string_view::npos &&
                          line.find("AutoExcluded") != std::string_view::npos;
        if (!drop) out.append(line);
        i = end;
    }
    return out;
}

}  // namespace

AutoExcludeRefresh RefreshStaleAutoExcluded(const project::Project& project,
                                            std::string_view al_text) {
    AutoExcludeRefresh out;

    std::vector<const project::AlFile*> stale;
    for (const project::AlFile& file : project.files) {
        if (!file.excluded || !file.exists) continue;
        if (file.kind != project::FileKind::Verilog && file.kind != project::FileKind::Vhdl) {
            continue;
        }
        stale.push_back(&file);
    }
    if (stale.empty() || project.top.empty()) return out;

    // 建一份"不过滤 AutoExcluded"的视图：过期的排除标记不能让我们自己看不见
    // 那些文件里定义的模块（否则可达性永远是空集）。
    project::Project view = project;
    for (project::AlFile& file : view.files) file.excluded = false;

    BuildOptions options;
    options.parse_threads = 1;  // 这个调用发生在 flow 启动前，不需要并行
    const BuildResult built = BuildIndex(view, LoadDiskFile, options);
    const HdlIndex& index = built.index;

    // 从 top 出发沿真实例化关系做可达性 BFS（module 名 -> 被例化的 module 名）。
    std::unordered_set<std::string> seen_modules;
    std::unordered_set<std::string> reachable_files;  // 小写、normalize 后的绝对路径
    std::vector<std::string> pending{project.top};
    while (!pending.empty()) {
        const std::string name = std::move(pending.back());
        pending.pop_back();
        const Module* module = index.ModuleByName(name);
        if (module == nullptr) continue;
        if (!seen_modules.insert(platform::LowerAscii(module->name)).second) continue;

        reachable_files.insert(platform::LowerAscii(platform::normalize_path(module->file)));
        // 该模块体内的例化：按行范围归属（同一文件可有多个 module）。
        for (const Instance* inst : index.InstancesOfFile(module->file)) {
            if (inst->line < module->line || inst->line > module->end_line) continue;
            if (!inst->module.empty()) pending.push_back(inst->module);
        }
    }
    if (reachable_files.empty()) return out;

    std::vector<const project::AlFile*> to_clear;
    for (const project::AlFile* file : stale) {
        const std::string key = platform::LowerAscii(platform::normalize_path(file->path));
        if (reachable_files.contains(key)) to_clear.push_back(file);
    }
    if (to_clear.empty()) return out;

    std::unordered_set<std::string> rel_keys;
    for (const project::AlFile* file : to_clear) {
        rel_keys.insert(platform::LowerAscii(file->rel.empty() ? file->path : file->rel));
    }
    std::string refreshed = ClearAutoExcludedLines(al_text, rel_keys);
    if (refreshed == al_text) return out;  // .al 文本里没找到可清的行：不改

    out.changed = true;
    out.new_al_text = std::move(refreshed);
    for (const project::AlFile* file : to_clear) {
        out.unexcluded.push_back(file->rel.empty() ? file->path : file->rel);
    }
    return out;
}

}  // namespace fpgalsp::hdl
