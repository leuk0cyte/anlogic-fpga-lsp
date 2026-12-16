r"""公开树去标识化（v2）：**单射**映射，避免多个不同名字被折叠成同一个占位符。

v1 的教训：
  * 用 `<subdir>` / `%WORKSPACE%` 当占位 → 出现在测试的路径模板里时
    `<` `>` 在 Windows 目录名非法，直接 create_directories 崩溃；
  * 用 `pwm_reg\d+_i -> bus_d` 这类**多对一**规则 → 测试夹具里原本 8 个不同信号
    去重后变 7 个，断言全红。

v2 原则：
  1) 占位符必须是普通标识符 / 合法路径段；
  2) 每个原始名映射到**唯一**占位（单射），保持去重/计数语义不变；
  3) 路径类替换只改目录名，不改结构。

用法：
    python tools/audit/sanitize_public.py <root>            # 就地净化
    python tools/audit/sanitize_public.py <root> --check     # 只检查（残留则退出码 1）
    python tools/audit/sanitize_public.py <root> --verbose   # 打印每个被改文件
"""
import argparse
import pathlib
import re
import sys

# 顺序敏感：先长后短、先复合后单词。映射必须单射。
REPLACEMENTS = [
    # ---- 路径 / 工程目录 ----
    (r"Y:\\\\sic\\\\MB252_unit", r"Y:\\corpus\\corpus_alpha"),
    (r"Y:/sic/MB252_unit", "Y:/corpus/corpus_alpha"),
    (r"Y:\\\\sic", r"Y:\\corpus"),
    (r"Y:/sic", "Y:/corpus"),
    (r"Y:\\\\whg_2l_3level", r"Y:\\corpus\\corpus_delta"),
    (r"Y:/whg_2l_3level", "Y:/corpus/corpus_delta"),
    (r"Anlogic_WHG_FPGA", "corpus_alpha"),
    (r"Anlogic_WHG", "corpus_delta"),
    (r"PCS_src", "sibling_src"),
    (r"\.\./net/y\.v", "../other/y.v"),
    # ---- 内部信号 / 总线名：**逐个单射**，不要用 \d+ 通配 ----
    (r"WHG/pwm_reg0_i", "TOP/bus_alpha"),
    (r"WHG/pwm_reg1_i", "TOP/bus_beta"),
    (r"WHG/pwm_reg2_i", "TOP/bus_gamma"),
    (r"WHG/pwm_reg3_i", "TOP/bus_delta"),
    (r"WHG/pwm_reg4_i", "TOP/bus_epsilon"),
    (r"WHG/pwm_reg5_i", "TOP/bus_zeta"),
    (r"WHG/pwm_reg6_i", "TOP/bus_eta"),
    (r"WHG/pwm_reg7_i", "TOP/bus_theta"),
    (r"WHG/e2e_hstat", "TOP/bus_status"),
    (r"WHG/e2e_cnt2l", "TOP/bus_counter"),
    (r"WHG/flag", "TOP/flag"),
    (r"pwm_reg0_i", "bus_alpha"),
    (r"pwm_reg1_i", "bus_beta"),
    (r"pwm_reg2_i", "bus_gamma"),
    (r"pwm_reg3_i", "bus_delta"),
    (r"pwm_reg4_i", "bus_epsilon"),
    (r"pwm_reg5_i", "bus_zeta"),
    (r"pwm_reg6_i", "bus_eta"),
    (r"pwm_reg7_i", "bus_theta"),
    (r"e2e_hstat", "bus_status"),
    (r"e2e_cnt2l", "bus_counter"),
    (r"cntT_q", "cnt_reg"),
    (r"d1_tx_s1", "tx_stage1"),
    # ---- 顶层模块名 / 文件名 ----
    (r"WHG\.v", "top.v"),
    (r"WHG/", "TOP/"),
    (r"\bWHG\b", "TOP"),
    # ---- 工程名 ----
    (r"MB252_unit", "corpus_alpha"),
    (r"mb252_unit", "corpus_alpha"),
    (r"MB210_sic", "corpus_beta"),
    (r"mb210_sic", "corpus_beta"),
    (r"MB293_rec_bt", "corpus_gamma"),
    (r"MB210_Anlogic", "CorpusBeta"),
    (r"MB210-H", "CorpusBeta"),
    (r"MB271_unit", "corpus_alpha"),
    (r"mb271_unit", "corpus_alpha"),
    (r"\bMB252\b", "CorpusAlpha"),
    (r"\bmb252\b", "corpus_alpha"),
    (r"\bMB210\b", "CorpusBeta"),
    (r"\bmb210\b", "corpus_beta"),
    (r"\bMB293\b", "CorpusGamma"),
    (r"\bMB271\b", "CorpusAlpha"),
    (r"slave_sc", "corpus_delta"),
    (r"master_sc", "corpus_epsilon"),
    (r"whg_2l_3level", "corpus_delta"),
    (r"MB263tmp", "corpus_zeta"),
    (r"\bMB263\b", "CorpusZeta"),
    (r"igbt_check", "sub_check"),
    (r"sixiangxian", "demo_project"),
    (r"leukocyte", "author"),
    (r"WORKSTATION-YH", "BUILD-HOST"),
    (r"D:/fpga", "C:/work"),
]

# 校验：命中即视为未净化（裸 "Anlogic" 是产品名，不算泄漏）
CHECK_PATTERNS = [
    r"MB252", r"mb252", r"MB210", r"mb210", r"MB293", r"MB271", r"mb271", r"MB263",
    r"igbt_check",
    r"slave_sc", r"master_sc", r"whg_2l", r"sixiangxian", r"Anlogic_WHG",
    r"PCS_src", r"leukocyte", r"WORKSTATION",
    r"Y:\\sic", r"Y:/sic", r"D:/fpga",
    r"\bWHG\b", r"WHG/", r"pwm_reg\d+_i", r"e2e_hstat", r"e2e_cnt2l",
]

TEXT_EXTS = {".cpp", ".h", ".hpp", ".c", ".cc", ".js", ".json", ".md", ".txt",
             ".py", ".ps1", ".cmd", ".cmake", ".yml", ".yaml", ".html", ".css",
             ".svg", ".vsixmanifest", ".xml", ".inc"}
SKIP_DIRS = {"node_modules", ".git", "build", "build-dev", "build-lto", "build-debug",
             "thirdparty", "__pycache__", ".vscode-test"}
TARGET_DIRS = ["src", "vscode-extension", "tests", "doc", "tools", "cmake", ".github"]
EXTRA_FILES = ["CMakeLists.txt", "CMakePresets.json", "README.md", "LICENSE"]


def iter_files(root: pathlib.Path):
    for name in TARGET_DIRS:
        base = root / name
        if not base.exists():
            continue
        for path in base.rglob("*"):
            if not path.is_file():
                continue
            if any(part in SKIP_DIRS or part.startswith(".vsc_") for part in path.parts):
                continue
            # 本脚本自己含有内部标识的**模式串**（用于校验），不能自我净化
            if path.name == "sanitize_public.py":
                continue
            if path.suffix.lower() not in TEXT_EXTS:
                continue
            yield path
    for extra in EXTRA_FILES:
        path = root / extra
        if path.is_file():
            yield path


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("root")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()

    root = pathlib.Path(args.root)
    if not root.is_dir():
        print(f"not a directory: {root}")
        return 2

    if args.check:
        dirty = 0
        for path in iter_files(root):
            try:
                text = path.read_text(encoding="utf-8")
            except UnicodeDecodeError:
                continue
            for i, line in enumerate(text.splitlines(), 1):
                for pattern in CHECK_PATTERNS:
                    if re.search(pattern, line):
                        dirty += 1
                        if dirty <= 40:
                            print(f"  {path.relative_to(root)}:{i} [{pattern}] "
                                  f"{line.strip()[:110]}")
                        break
        print(f"\n未净化命中: {dirty} 处")
        return 1 if dirty else 0

    changed = 0
    for path in iter_files(root):
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            continue
        updated = text
        for pattern, replacement in REPLACEMENTS:
            updated = re.sub(pattern, replacement, updated)
        if updated != text:
            path.write_text(updated, encoding="utf-8")
            changed += 1
            if args.verbose:
                print(f"  sanitized: {path.relative_to(root)}")
    print(f"已净化文件: {changed}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
