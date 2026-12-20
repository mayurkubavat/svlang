/**
 * Quick-fix middleware merging server repairs with rule documentation,
 * external `.svlang/waivers.json` waivers, and settings ignore actions.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import { ServerStatus } from './types';

/**
 * Merge LSP server code actions with client-side Explain, external waiver,
 * and ignore quick-fixes while keeping automatic `source.fixAll` runs clean.
 *
 * Ordering guarantees:
 * 1. Automated code repairs from the server.
 * 2. Rule explanation actions (`svlang.explainRule`).
 * 3. Server-provided inline waivers.
 * 4. External `.svlang/waivers.json` and settings suppressions.
 *
 * @param serverActions - Actions returned by the language server.
 * @param document - Target text document.
 * @param context - Code action invocation context and diagnostics.
 * @returns Ordered list of code actions presented in the Quick Fix menu.
 */
export function mergeQuickFixes(
    serverActions: (vscode.CodeAction | vscode.Command)[],
    document: vscode.TextDocument,
    context: vscode.CodeActionContext
): (vscode.CodeAction | vscode.Command)[] {
    if (context.only && !context.only.contains(vscode.CodeActionKind.QuickFix)) {
        return serverActions;
    }
    const explanations: vscode.CodeAction[] = [];
    const suppressions: vscode.CodeAction[] = [];
    const seenLineKey = new Set<string>();
    const seenRule = new Set<string>();
    const fileName = path.basename(document.uri.fsPath);

    for (const diag of context.diagnostics) {
        if (diag.source !== 'svlang-lint') {
            continue;
        }
        const code = typeof diag.code === 'object' ? String(diag.code.value) : String(diag.code ?? '');
        if (!code || code === 'CMP-ERR-001' || code === 'CMP-ERR-002' || code === 'SVL-WVR-002') {
            continue;
        }
        const line1 = diag.range.start.line + 1;
        const lineKey = `${code}:${line1}`;

        if (vscode.workspace.workspaceFolders?.length && !seenLineKey.has(lineKey)) {
            seenLineKey.add(lineKey);
            const waiveLine = new vscode.CodeAction(
                `Waive ${code} on line ${line1} in .svlang/waivers.json`,
                vscode.CodeActionKind.QuickFix
            );
            waiveLine.command = {
                command: 'svlang.waiveFindingLine',
                title: waiveLine.title,
                arguments: [code, document.uri.toString(), line1]
            };
            waiveLine.diagnostics = [diag];
            suppressions.push(waiveLine);
        }

        if (seenRule.has(code)) {
            continue;
        }
        seenRule.add(code);

        if (vscode.workspace.workspaceFolders?.length) {
            const waiveFile = new vscode.CodeAction(
                `Waive ${code} for ${fileName} in .svlang/waivers.json`,
                vscode.CodeActionKind.QuickFix
            );
            waiveFile.command = {
                command: 'svlang.waiveRuleFile',
                title: waiveFile.title,
                arguments: [code, document.uri.toString()]
            };
            waiveFile.diagnostics = [diag];
            suppressions.push(waiveFile);

            const wsAction = new vscode.CodeAction(
                `Ignore ${code} in Workspace Settings`,
                vscode.CodeActionKind.QuickFix
            );
            wsAction.command = {
                command: 'svlang.ignoreRuleWorkspace',
                title: wsAction.title,
                arguments: [code]
            };
            wsAction.diagnostics = [diag];
            suppressions.push(wsAction);
        }

        const explainAction = new vscode.CodeAction(
            `Explain ${code} (Open Rule Documentation)`,
            vscode.CodeActionKind.QuickFix
        );
        explainAction.command = {
            command: 'svlang.explainRule',
            title: explainAction.title,
            arguments: [code]
        };
        explainAction.diagnostics = [diag];
        explanations.push(explainAction);

        const userAction = new vscode.CodeAction(
            `Ignore ${code} in User Settings`,
            vscode.CodeActionKind.QuickFix
        );
        userAction.command = {
            command: 'svlang.ignoreRuleUser',
            title: userAction.title,
            arguments: [code]
        };
        userAction.diagnostics = [diag];
        suppressions.push(userAction);
    }
    const repairs = serverActions.filter(action => !action.title.startsWith('Waive '));
    const inlineWaivers = serverActions.filter(action => action.title.startsWith('Waive '));
    return [...repairs, ...explanations, ...inlineWaivers, ...suppressions];
}

/**
 * Append a rule ID to `svlang.lint.ignore` in Workspace or Global settings.
 *
 * @param ruleId - Rule ID to ignore (prompts user when omitted).
 * @param target - VS Code configuration scope (`Workspace` or `Global`).
 * @param latestStatus - Latest server status used to warn about `filesystemFirst`.
 */
export async function addIgnoredRule(
    ruleId: string | undefined,
    target: vscode.ConfigurationTarget,
    latestStatus: ServerStatus
): Promise<void> {
    const id = ruleId ?? (await vscode.window.showInputBox({ prompt: 'Rule ID to ignore (e.g. SVL-STY-104)' }))?.trim();
    if (!id) {
        return;
    }
    const cfg = vscode.workspace.getConfiguration('svlang');
    const existing = cfg.get<string[]>('lint.ignore', []);
    if (!existing.includes(id)) {
        await cfg.update('lint.ignore', [...existing, id], target);
    }
    if (latestStatus.hasConfig && cfg.get<string>('lint.configPreference', 'filesystemFirst') === 'filesystemFirst') {
        const choice = await vscode.window.showInformationMessage(
            `Added ${id} to svlang.lint.ignore. Because a repository config exists, switch configPreference to "editorFirst" if you want VS Code settings to override it.`,
            'Use editorFirst'
        );
        if (choice === 'Use editorFirst') {
            await cfg.update('lint.configPreference', 'editorFirst', target);
        }
    }
}
