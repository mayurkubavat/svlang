/**
 * Native `svlang` executable discovery and missing-binary notification helpers.
 */

import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import * as vscode from 'vscode';

const warned = new Set<string>();

/**
 * Clear cached missing-binary warning state so restarts can re-notify if needed.
 */
export function clearBinaryWarnings(): void {
    warned.clear();
}

/**
 * Display a one-time warning when a required native binary cannot be located.
 *
 * @param binary - Executable name (for example `"svlang"`).
 * @param setting - VS Code setting key configuring the binary path.
 * @param what - Human-readable feature summary affected by the missing binary.
 */
export function warnMissingBinary(binary: string, setting: string, what: string): void {
    if (warned.has(binary)) {
        return;
    }
    warned.add(binary);
    vscode.window
        .showWarningMessage(
            `svlang: \`${binary}\` was not found, so ${what} is off. Install \`svlang\` or set ${setting}.`,
            'Open Settings'
        )
        .then(choice => {
            if (choice) {
                void vscode.commands.executeCommand('workbench.action.openSettings', setting);
            }
        });
}

/**
 * Resolve the filesystem path to a bundled or user-configured native executable.
 *
 * Checks an explicit configured path first, then the extension's platform-specific
 * bundled `bin/<platform>-<arch>/` directory, and finally `PATH`.
 *
 * @param context - Extension activation context used to resolve bundled paths.
 * @param configured - Configured setting value (may be `"svlang"` or an explicit path).
 * @param name - Default bare executable name without extension.
 * @returns Resolved executable path, or `undefined` if not found.
 */
export function resolveExecutable(
    context: vscode.ExtensionContext,
    configured: string,
    name: string
): string | undefined {
    const isWin = process.platform === 'win32';
    const exe = isWin ? `${name}.exe` : name;
    if (configured && configured !== name && configured !== exe) {
        const expanded = configured.replace(/^~(?=[/\\]|$)/, os.homedir());
        const abs = path.isAbsolute(expanded)
            ? expanded
            : path.join(vscode.workspace.workspaceFolders?.[0]?.uri.fsPath ?? '', expanded);
        if (isExecutable(abs)) {
            return abs;
        }
        if (isWin && !abs.toLowerCase().endsWith('.exe') && isExecutable(`${abs}.exe`)) {
            return `${abs}.exe`;
        }
        return onPath(expanded);
    }
    const bundled = context.asAbsolutePath(path.join('bin', `${process.platform}-${process.arch}`, exe));
    if (isExecutable(bundled)) {
        return bundled;
    }
    return onPath(exe);
}

/**
 * Check whether `p` exists on disk as a regular executable file.
 *
 * @param p - Candidate filesystem path.
 * @returns `true` if `p` is an executable file.
 */
export function isExecutable(p: string): boolean {
    try {
        fs.accessSync(p, fs.constants.X_OK);
        return fs.statSync(p).isFile();
    } catch {
        return false;
    }
}

/**
 * Search `process.env.PATH` for an executable matching `exe`.
 *
 * @param exe - Bare executable name (with or without `.exe` on Windows).
 * @returns Full path to the first matching executable, or `undefined`.
 */
export function onPath(exe: string): string | undefined {
    const isWin = process.platform === 'win32';
    const candidates = isWin && !exe.toLowerCase().endsWith('.exe') ? [exe, `${exe}.exe`] : [exe];
    for (const dir of (process.env.PATH ?? '').split(path.delimiter)) {
        if (!dir) {
            continue;
        }
        for (const cand of candidates) {
            const full = path.join(dir, cand);
            if (isExecutable(full)) {
                return full;
            }
        }
    }
    return undefined;
}
