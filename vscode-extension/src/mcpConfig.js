// Pure helpers for the MCP server definition / copied configuration.
//
// Kept free of the `vscode` import so test/run.js can exercise it with plain node.

'use strict';

const path = require('path');
const { resolveStateDir } = require('./stateDir');

const SERVER_LABEL = 'Anlogic FPGA LSP';
const SERVER_NAME = 'fpga-lsp';

function pythonPathValue(serverRoot, existing) {
    return [serverRoot, existing].filter(Boolean).join(path.delimiter);
}

/**
 * Build the args for the **native** server (`fpgalsp-native.exe --mcp ...`).
 * @param {{root?: string, project?: string, tdPath?: string, logFile?: string,
 *          allowFlow?: boolean, allowWrite?: boolean}} options
 */
function nativeArgs(options) {
    const opts = options || {};
    // Phase 2 / B1：attach 模式只做 stdio <-> loopback 字节泵，engine 在 LSP 进程里。
    if (opts.attachPort) {
        return ['--mcp', '--attach-port', String(opts.attachPort)];
    }
    const args = ['--mcp'];
    if (opts.root) args.push('--root', opts.root);
    if (opts.project) args.push('--project', opts.project);
    if (opts.tdPath) args.push('--td', opts.tdPath);
    if (opts.logFile) args.push('--log', opts.logFile);
    if (opts.allowFlow) args.push('--allow-flow');
    if (opts.allowWrite) args.push('--allow-write');
    return args;
}

/**
 * @param {{
 *   root: string, project?: string, serverRoot: string, tdPath?: string,
 *   logFile?: string, allowFlow?: boolean, allowWrite?: boolean,
 *   existingPythonPath?: string, nativeExe?: string
 * }} options
 */
function buildMcpServerOptions(options) {
    const opts = options || {};
    if (!opts.root) throw new Error('MCP server requires a workspace root');

    // 原生 exe 优先：不需要 PYTHONPATH，参数形状也不同（`--mcp` 而不是 `-m fpgalsp.mcp`）
    if (opts.nativeExe) {
        return {
            label: SERVER_LABEL,
            command: opts.nativeExe,
            args: nativeArgs({
                root: opts.root,
                project: opts.project,
                tdPath: opts.tdPath,
                logFile: opts.logFile || path.join(resolveStateDir(opts.root), 'logs', 'mcp.log'),
                allowFlow: opts.allowFlow,
                allowWrite: opts.allowWrite,
                attachPort: opts.attachPort,
            }),
            cwd: opts.root,
            env: { FPGALSP_STATE_DIR: resolveStateDir(opts.root) },
            version: opts.version || '',
        };
    }

    if (!opts.serverRoot) throw new Error('MCP server requires the fpga-lsp server root');
    const args = ['-m', 'fpgalsp.mcp', '--root', opts.root];
    if (opts.project) args.push('--project', opts.project);
    if (opts.tdPath) args.push('--td', opts.tdPath);
    const logFile = opts.logFile || path.join(resolveStateDir(opts.root), 'logs', 'mcp.log');
    args.push('--log', logFile);
    if (opts.allowFlow) args.push('--allow-flow');
    if (opts.allowWrite) args.push('--allow-write');
    return {
        label: SERVER_LABEL,
        command: opts.pythonPath || 'python',
        args,
        cwd: opts.root,
        env: { PYTHONPATH: pythonPathValue(opts.serverRoot, opts.existingPythonPath) },
        version: opts.version || '',
    };
}

/** Workspace-scoped server entry: use VS Code's ${workspaceFolder}, not a hardcoded disk path. */
function buildWorkspaceMcpServerOptions(options) {
    const opts = options || {};
    const root = '${workspaceFolder}';
    // 便携 JSON 在生成期拿不到真实工程路径，只能用 VS Code 的变量替换。
    // 用 ${env:TEMP} 而不是 ${root}/.fpgalsp：否则每装一次 MCP 就在工作目录里留下 .fpgalsp。
    const portableState = '${env:TEMP}/fpgalsp/fpga-lsp';

    if (opts.nativeExe) {
        return {
            label: SERVER_LABEL,
            command: opts.nativeExe,
            args: nativeArgs({
                root,
                tdPath: opts.tdPath,
                logFile: `${portableState}/logs/mcp.log`,
                allowFlow: opts.allowFlow,
                allowWrite: opts.allowWrite,
            }),
            env: { FPGALSP_STATE_DIR: portableState },
            version: opts.version || '',
        };
    }

    if (!opts.serverRoot) throw new Error('MCP server requires the fpga-lsp server root');
    const args = ['-m', 'fpgalsp.mcp', '--root', root,
        '--log', `${portableState}/logs/mcp.log`];
    if (opts.tdPath) args.push('--td', opts.tdPath);
    if (opts.allowFlow) args.push('--allow-flow');
    if (opts.allowWrite) args.push('--allow-write');
    return {
        label: SERVER_LABEL,
        command: opts.pythonPath || 'python',
        args,
        env: { PYTHONPATH: pythonPathValue(opts.serverRoot, opts.existingPythonPath) },
        version: opts.version || '',
    };
}

/**
 * 导出配置（`.mcp.json` / `.vscode/mcp.json`）**绝不能**来自 attach 模式定义。
 *
 * attach 模式（`--mcp --attach-port <port>`）只做 stdio <-> 本机 loopback 的字节泵，
 * engine 活在当前 LSP 进程里。把它导出给外部客户端有两个致命问题：
 *   1. 端口是本次会话的临时 port，客户端下次启动就失效；
 *   2. 该分支**不携带** `--allow-flow` / `--allow-write` / `--td` / `--root`，
 *      所以设置里的权限开关会静默丢失（0.36.6 的 portable 就是这个 bug）。
 * 宁可显式报错，也不要写出一个"看起来装好了、实际不能用"的配置。
 */
function assertExportable(definition, format) {
    const args = (definition && definition.args) || [];
    if (args.includes('--attach-port')) {
        throw new Error(
            `refusing to export an attach-mode definition as ${format} MCP config ` +
            '(it carries an ephemeral --attach-port and drops --allow-flow/--allow-write); ' +
            'use buildWorkspaceMcpServerOptions() instead');
    }
}

/** VS Code `.vscode/mcp.json` shape (`servers`). */
function buildVsCodeConfig(definition) {
    assertExportable(definition, 'VS Code');
    const server = {
        type: 'stdio',
        command: definition.command,
        args: definition.args,
        env: definition.env,
    };
    return { servers: { [SERVER_NAME]: server } };
}

/** Portable `.mcp.json` / Claude-Cline shape (`mcpServers`). */
function buildPortableConfig(definition) {
    assertExportable(definition, 'portable');
    return {
        mcpServers: {
            [SERVER_NAME]: {
                command: definition.command,
                args: definition.args,
                env: definition.env,
            },
        },
    };
}

module.exports = {
    SERVER_LABEL,
    SERVER_NAME,
    buildMcpServerOptions,
    buildVsCodeConfig,
    buildWorkspaceMcpServerOptions,
    buildPortableConfig,
    assertExportable,
};
