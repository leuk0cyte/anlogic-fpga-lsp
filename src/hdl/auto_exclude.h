// =============================================================================
//  src/hdl/auto_exclude.h —— 刷新 .al 里过期的 AutoExcluded 标记
// =============================================================================
//  背景（2026-12-16，Y:\corpus_zeta）：
//    .al 里 src/sub_check.v 带着 AutoExcluded="true"，但 top.v:144 实际例化了
//    sub_check。TD GUI 打开工程时会重新扫描模块引用关系、把过期的 AutoExcluded
//    刷新掉（实测 GUI 打开后的 .al 删掉了该标记）；TD CLI 的 open_project 不做这
//    件事，于是 flow 跑 syn_1 时 read_design 把 sub_check 当黑盒：
//        HDL-8007 ERROR: sub_check is a black box in ../../src/system/top.v(144)
//    → PRJ-8806 → 整个 flow 失败，而同一工程用 GUI 打开再跑却能成功。
//
//  这里做与 GUI 相同的"重新扫描关系"的一个**安全子集**：
//    只把「AutoExcluded=true 但模块能从 top 经真实例化到达」的文件解除排除。
//    不新排除任何文件 —— 索引的解析误差不应导致仍在用的文件被排除。
// =============================================================================

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "project/al_project.h"

namespace fpgalsp::hdl {

struct AutoExcludeRefresh {
    bool changed = false;
    // changed=true 时是刷新后的 .al 全文（其余行逐字节保持）；
    std::string new_al_text;
    // 被解除 AutoExcluded 的路径（.al 里 <File Path="..."> 的写法，按文件顺序）。
    std::vector<std::string> unexcluded;
};

// 仅当工程里存在 AutoExcluded=true 的 HDL 文件时才需要干活。
// 不读写磁盘：调用方负责读 .al 原文、写完把 new_al_text 保存回 .al。
AutoExcludeRefresh RefreshStaleAutoExcluded(const project::Project& project,
                                            std::string_view al_text);

}  // namespace fpgalsp::hdl
