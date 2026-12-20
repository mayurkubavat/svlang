/**
 * VS Code settings accessors, document classification, path containment checks,
 * and workspace config discovery helpers.
 */

import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { LspRange, SV_LANGUAGES } from './types';

/**
 * Read a setting from the `svlang` namespace, falling back to a legacy
 * `svlang-lint` setting key when explicitly configured by the user.
 *
 * @param key - Primary key under `svlang.*`.
 * @param legacyKey - Legacy key under `svlang-lint.*`.
 * @param fallback - Default value when neither namespace configures the setting.
 * @returns Resolved setting value.
 */
export function getSetting<T>(key: string, legacyKey: string, fallback: T): T {
    const primary = vscode.workspace.getConfiguration('svlang');
    const legacy = vscode.workspace.getConfiguration('svlang-lint');
    const inspected = primary.inspect<T>(key);
    if (
        inspected?.workspaceFolderValue !== undefined ||
        inspected?.workspaceValue !== undefined ||
        inspected?.globalValue !== undefined
    ) {
        return primary.get<T>(key, fallback);
    }
    const leg = legacy.inspect<T>(legacyKey);
    if (
        leg?.workspaceFolderValue !== undefined ||
        leg?.workspaceValue !== undefined ||
        leg?.globalValue !== undefined
    ) {
        return legacy.get<T>(legacyKey, fallback);
    }
    return primary.get<T>(key, fallback);
}

/**
 * Resolve the effective automatic lint trigger mode (`"onType"`, `"onSave"`, or `"off"`).
 *
 * @returns Effective lint trigger mode respecting `svlang.enable`.
 */
export function effectiveTrigger(): 'onType' | 'onSave' | 'off' {
    const enabled = getSetting<boolean>('enable', 'enable', true);
    if (!enabled) {
        return 'off';
    }
    const raw = vscode.workspace.getConfiguration('svlang').get<string>('lint.trigger', 'off');
    if (raw === 'onType' || raw === 'onSave') {
        return raw;
    }
    return 'off';
}

/**
 * Snapshot all live lint and compilation options sent to `svlang lsp`.
 *
 * @returns Plain options object accepted by `initialize` and `svlang/setLintOptions`.
 */
export function collectLintOptions() {
    const cfg = vscode.workspace.getConfiguration('svlang');
    const enabled = getSetting<boolean>('enable', 'enable', true);
    return {
        trigger: effectiveTrigger(),
        syntaxDiagnostics: enabled && cfg.get<boolean>('diagnostics.syntaxAndSemantics', true),
        codeLens: cfg.get<boolean>('codeLens.enable', true),
        preset: getSetting<string>('preset', 'preset', '').trim(),
        configPath: cfg.get<string>('lint.configPath', '').trim(),
        configPreference: cfg.get<string>('lint.configPreference', 'filesystemFirst'),
        requireConfig: cfg.get<boolean>('lint.requireConfig', false),
        select: cfg.get<string[]>('lint.select', []),
        ignore: cfg.get<string[]>('lint.ignore', []),
        filelists: cfg.get<string[]>('compile.filelists', []),
        defines: cfg.get<string[]>('compile.defines', []),
        includeDirs: cfg.get<string[]>('compile.includeDirs', []),
        target: cfg.get<string>('target', '').trim()
    };
}

/**
 * Choose `Workspace` configuration target when a workspace folder is open, else `Global`.
 *
 * @returns VS Code configuration target for settings updates.
 */
export function configTarget(): vscode.ConfigurationTarget {
    return vscode.workspace.workspaceFolders?.length
        ? vscode.ConfigurationTarget.Workspace
        : vscode.ConfigurationTarget.Global;
}

/**
 * Synchronize `svlang.files.extraExtensions` into VS Code's `files.associations`.
 */
export async function syncExtraExtensions(): Promise<void> {
    const cfg = vscode.workspace.getConfiguration('svlang');
    const extras = cfg.get<string[]>('files.extraExtensions', []);
    if (!extras.length) {
        return;
    }
    const filesCfg = vscode.workspace.getConfiguration('files');
    const assoc = { ...(filesCfg.get<Record<string, string>>('associations') ?? {}) };
    let changed = false;
    for (const raw of extras) {
        const ext = raw.trim();
        if (!ext) {
            continue;
        }
        const pat = ext.startsWith('*.') ? ext : ext.startsWith('.') ? `*${ext}` : `*.${ext}`;
        if (assoc[pat] !== 'systemverilog') {
            assoc[pat] = 'systemverilog';
            changed = true;
        }
    }
    if (changed) {
        await filesCfg.update('associations', assoc, configTarget());
    }
}

/**
 * Check whether `doc` is a SystemVerilog or Verilog source file.
 *
 * @param doc - Candidate text document.
 * @returns `true` if `doc` has language ID `systemverilog` or `verilog`.
 */
export function isSvSourceDocument(doc: vscode.TextDocument | undefined): boolean {
    return Boolean(doc && (doc.languageId === 'systemverilog' || doc.languageId === 'verilog'));
}

/**
 * Check whether `doc` is a SystemVerilog/collateral source or svlang config file.
 *
 * @param doc - Candidate text document.
 * @returns `true` if the document belongs to svlang's managed file set.
 */
export function isSvDocument(doc: vscode.TextDocument | undefined): boolean {
    if (!doc) {
        return false;
    }
    if (SV_LANGUAGES.has(doc.languageId)) {
        return true;
    }
    const base = path.basename(doc.fileName);
    return (
        base === 'svlang.json' ||
        base === 'svlang_lint_config.py' ||
        base === 'svlang-lint.json' ||
        base === '.svlang-lint.json' ||
        doc.fileName.includes(`${path.sep}.svlang${path.sep}`) ||
        doc.fileName.includes(`${path.sep}.svlang-lint${path.sep}`)
    );
}

/**
 * Check whether `filePath` lies inside `root` without false positives on sibling
 * directories that share a string prefix (for example `/repo` vs `/repo-extra`).
 *
 * @param root - Candidate ancestor directory path.
 * @param filePath - File or directory path to test.
 * @returns `true` when `filePath` is equal to or nested inside `root`.
 */
export function isPathWithinRoot(root: string, filePath: string): boolean {
    if (!root) {
        return false;
    }
    const rel = path.relative(root, filePath);
    return !path.isAbsolute(rel) && rel !== '..' && !rel.startsWith(`..${path.sep}`);
}

/**
 * Locate the highest-priority svlang configuration file in the first workspace folder.
 *
 * @returns Absolute path to the discovered config file, or `undefined`.
 */
export function findWorkspaceConfigFile(): string | undefined {
    const root = vscode.workspace.workspaceFolders?.[0]?.uri.fsPath;
    if (!root) {
        return undefined;
    }
    for (const rel of [
        '.svlang/project.json',
        '.svlang/config.py',
        '.svlang/config.json',
        'svlang.json',
        '.svlang-lint/config.py',
        '.svlang-lint/config.json',
        'svlang_lint_config.py',
        '.svlang-lint.py',
        '.svlang-lint.json',
        'svlang-lint.json'
    ]) {
        const full = path.join(root, rel);
        if (fs.existsSync(full)) {
            return full;
        }
    }
    return undefined;
}

/**
 * Build a `vscode.open` command jumping directly to an LSP range in `uriStr`.
 *
 * @param uriStr - Document URI string.
 * @param r - Target LSP range to select.
 * @param title - Command title shown in accessibility and tooltips.
 * @returns Configured `vscode.Command`.
 */
export function openRangeCmd(uriStr: string, r: LspRange, title: string): vscode.Command {
    return {
        command: 'vscode.open',
        title,
        arguments: [
            vscode.Uri.parse(uriStr),
            { selection: new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character) }
        ]
    };
}

/**
 * Promote generic XML documents containing IP-XACT / SPIRIT tags to the `ipxact` language mode.
 *
 * @param doc - Opened text document to inspect.
 */
export function maybePromoteIpxactDocument(doc: vscode.TextDocument): void {
    if (doc.languageId !== 'xml' && !doc.fileName.toLowerCase().endsWith('.xml')) {
        return;
    }
    if (doc.languageId === 'ipxact') {
        return;
    }
    const head = doc.getText(new vscode.Range(0, 0, Math.min(doc.lineCount, 80), 0));
    if (
        head.includes('<ipxact:') ||
        head.includes('<spirit:') ||
        head.includes('xmlns:ipxact') ||
        head.includes('xmlns:spirit') ||
        (head.includes('<component') && head.includes('<memoryMaps'))
    ) {
        void vscode.languages.setTextDocumentLanguage(doc, 'ipxact');
    }
}
