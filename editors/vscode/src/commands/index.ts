/**
 * Registration of all svlang VS Code commands and barrel exports for command handlers.
 */

import * as vscode from 'vscode';
import { clearBinaryWarnings } from '../binary';
import {
    getClient,
    getLatestStatus,
    getUiRefs,
    patchLatestStatus,
    refreshProjectInfo,
    startServer,
    stopServer
} from '../client';
import { configTarget, effectiveTrigger, getSetting } from '../config';
import { addIgnoredRule } from '../quickFixes';
import { LspLoc, LspPos, PRESETS } from '../types';
import { showControlMenu, showProjectMenu } from './menus';
import {
    expandMacroAtCursor,
    importSimulatorCommand,
    openActiveConfig,
    openWaiversFile,
    runMaterializeProject,
    runProjectLint,
    runQuickLinterSetup,
    runUpdateBaseline,
    selectActiveFilelist,
    selectActiveTarget,
    showRuleExplanation,
    traceSignalAtCursor,
    waiveFindingInProject
} from './project';

export { showControlMenu, showProjectMenu } from './menus';
export {
    createProjectFiles,
    expandMacroAtCursor,
    importSimulatorCommand,
    openActiveConfig,
    openWaiversFile,
    runMaterializeProject,
    runProjectLint,
    runQuickLinterSetup,
    runUpdateBaseline,
    selectActiveFilelist,
    selectActiveTarget,
    showRuleExplanation,
    supportsProjectOption,
    traceSignalAtCursor,
    waiveFindingInProject
} from './project';

/**
 * Trigger an on-demand lint pass for open files, guaranteeing the status bar
 * spinner resets even if the LSP request rejects or settles without a notification.
 *
 * @param context - Extension activation context.
 */
export async function runLintNow(context: vscode.ExtensionContext): Promise<void> {
    if (!getClient()) {
        await startServer(context);
    }
    const server = getClient();
    if (!server) {
        return;
    }
    const prevState = getLatestStatus().state;
    patchLatestStatus({ state: 'linting' });
    try {
        await server.sendRequest('svlang/lintNow', {});
    } catch (err) {
        vscode.window.showWarningMessage(`svlang lint failed: ${err}`);
    } finally {
        if (getLatestStatus().state === 'linting') {
            patchLatestStatus({ state: prevState === 'linting' ? 'ready' : prevState });
        }
    }
}

/**
 * Register all `svlang.*` VS Code commands on the extension subscription list.
 *
 * @param context - Extension activation context.
 */
export function registerCommands(context: vscode.ExtensionContext): void {
    context.subscriptions.push(
        vscode.commands.registerCommand('svlang.openMenu', () => showControlMenu(context)),
        vscode.commands.registerCommand('svlang.projectMenu', () => showProjectMenu(context)),
        vscode.commands.registerCommand('svlang.quickSetupLinter', () => runQuickLinterSetup(context)),
        vscode.commands.registerCommand('svlang.lintNow', () => runLintNow(context)),
        vscode.commands.registerCommand('svlang.lintProject', () => runProjectLint(context)),
        vscode.commands.registerCommand('svlang.rerunProjectLint', () =>
            runProjectLint(context, getUiRefs()?.triageProvider.auditPreset)
        ),
        vscode.commands.registerCommand('svlang.updateBaseline', () => runUpdateBaseline(context)),
        vscode.commands.registerCommand('svlang.selectTarget', async (targetName?: string) => {
            await selectActiveTarget(targetName);
        }),
        vscode.commands.registerCommand(
            'svlang.expandMacro',
            async (arg?: { uri?: string; line?: number; character?: number }) => {
                await expandMacroAtCursor(context, arg);
            }
        ),
        vscode.commands.registerCommand('svlang.switchTrigger', async () => {
            const cur = effectiveTrigger();
            const picked = await vscode.window.showQuickPick(
                [
                    {
                        label: '$(zap) On Type',
                        value: 'onType',
                        description:
                            cur === 'onType'
                                ? 'Current — lint after typing pauses (250 ms)'
                                : 'Lint after typing pauses (250 ms)'
                    },
                    {
                        label: '$(save) On Save',
                        value: 'onSave',
                        description:
                            cur === 'onSave'
                                ? 'Current — lint on file open and save'
                                : 'Lint only when files are opened or saved'
                    },
                    {
                        label: '$(svlang-logo) Off (Browsing + Syntax/Semantics)',
                        value: 'off',
                        description:
                            cur === 'off'
                                ? 'Current — code browsing + IEEE 1800 syntax/semantics; Lint Now anytime'
                                : 'Code browsing + IEEE 1800 syntax/semantics; run Lint Now anytime'
                    }
                ],
                { placeHolder: 'Select when svlang runs automatic lint checks' }
            );
            if (!picked) {
                return;
            }
            const cfg = vscode.workspace.getConfiguration('svlang');
            if (picked.value !== 'off' && !cfg.get<boolean>('enable', true)) {
                await cfg.update('enable', true, configTarget());
            }
            await cfg.update('lint.trigger', picked.value, configTarget());
        }),
        vscode.commands.registerCommand('svlang.switchPreset', async () => {
            const cur = getSetting<string>('preset', 'preset', '');
            const picked = await vscode.window.showQuickPick(
                PRESETS.map(p => ({
                    label: p.value === cur ? `$(check) ${p.label}` : p.label,
                    description: p.description,
                    value: p.value
                })),
                { placeHolder: 'Select svlang lint preset' }
            );
            if (picked) {
                await vscode.workspace.getConfiguration('svlang').update('preset', picked.value, configTarget());
            }
        }),
        vscode.commands.registerCommand('svlang.setDefines', async () => {
            const cfg = vscode.workspace.getConfiguration('svlang');
            const current = cfg.get<string[]>('compile.defines', []);
            const raw = await vscode.window.showInputBox({
                title: 'svlang: Active Preprocessor Defines',
                prompt: 'Comma- or space-separated defines (e.g. SYNTHESIS, FORMAL, WIDTH=64). Leave empty to clear.',
                value: current.join(', ')
            });
            if (raw === undefined) {
                return;
            }
            const list = raw
                .split(/[,\s]+/)
                .map(s => s.trim())
                .filter(Boolean);
            await cfg.update('compile.defines', list, configTarget());
        }),
        vscode.commands.registerCommand('svlang.saveAutoProject', () =>
            runMaterializeProject(context, 'json', false)
        ),
        vscode.commands.registerCommand('svlang.generateFilelist', () =>
            runMaterializeProject(context, 'filelist', false)
        ),
        vscode.commands.registerCommand('svlang.selectFilelist', () => selectActiveFilelist()),
        vscode.commands.registerCommand('svlang.importSimCommand', () => importSimulatorCommand(context)),
        vscode.commands.registerCommand('svlang.initConfig', () =>
            runMaterializeProject(context, 'json', false)
        ),
        vscode.commands.registerCommand('svlang.openConfig', () => openActiveConfig()),
        vscode.commands.registerCommand('svlang.openWaivers', () => openWaiversFile()),
        vscode.commands.registerCommand(
            'svlang.waiveFindingLine',
            async (ruleId: string, uriStr: string, line1Based: number) => {
                await waiveFindingInProject(ruleId, uriStr, line1Based);
            }
        ),
        vscode.commands.registerCommand('svlang.waiveRuleFile', async (ruleId: string, uriStr: string) => {
            await waiveFindingInProject(ruleId, uriStr, 0);
        }),
        vscode.commands.registerCommand('svlang.explainRule', async (ruleId?: string) => {
            await showRuleExplanation(ruleId);
        }),
        vscode.commands.registerCommand('svlang.openSettings', () => {
            void vscode.commands.executeCommand('workbench.action.openSettings', '@ext:svlang.svlang');
        }),
        vscode.commands.registerCommand(
            'svlang.traceSignal',
            async (arg?: { uri?: string; line?: number; character?: number }) => {
                await traceSignalAtCursor(arg);
            }
        ),
        vscode.commands.registerCommand('svlang.refreshProjectView', () => {
            void refreshProjectInfo(true);
        }),
        vscode.commands.registerCommand('svlang.refreshRtlHierarchy', () => {
            getUiRefs()?.rtlProvider.refresh();
        }),
        vscode.commands.registerCommand('svlang.refreshUvmHierarchy', () => {
            getUiRefs()?.uvmProvider.refresh();
        }),
        vscode.commands.registerCommand('svlang.openLocation', async (uriStr: string, pos: LspPos) => {
            const targetUri = vscode.Uri.parse(uriStr);
            const p = new vscode.Position(pos?.line ?? 0, pos?.character ?? 0);
            await vscode.window.showTextDocument(targetUri, { selection: new vscode.Range(p, p) });
        }),
        vscode.commands.registerCommand(
            'svlang.peekLocations',
            async (uriStr: string, pos: LspPos, locs: LspLoc[]) => {
                if (!locs?.length) {
                    return;
                }
                if (locs.length === 1) {
                    const only = locs[0];
                    const r = only.range;
                    await vscode.window.showTextDocument(vscode.Uri.parse(only.uri), {
                        selection: new vscode.Range(r.start.line, r.start.character, r.end.line, r.end.character)
                    });
                    return;
                }
                const vscodeLocs = locs.map(
                    l =>
                        new vscode.Location(
                            vscode.Uri.parse(l.uri),
                            new vscode.Range(
                                l.range.start.line,
                                l.range.start.character,
                                l.range.end.line,
                                l.range.end.character
                            )
                        )
                );
                await vscode.commands.executeCommand(
                    'editor.action.peekLocations',
                    vscode.Uri.parse(uriStr),
                    new vscode.Position(pos.line, pos.character),
                    vscodeLocs,
                    'peek'
                );
            }
        ),
        vscode.commands.registerCommand('svlang.ignoreRuleWorkspace', async (ruleId?: string) => {
            await addIgnoredRule(ruleId, vscode.ConfigurationTarget.Workspace, getLatestStatus());
        }),
        vscode.commands.registerCommand('svlang.ignoreRuleUser', async (ruleId?: string) => {
            await addIgnoredRule(ruleId, vscode.ConfigurationTarget.Global, getLatestStatus());
        }),
        vscode.commands.registerCommand('svlang.showOutput', () => {
            getClient()?.outputChannel.show(true);
        }),
        vscode.commands.registerCommand('svlang.restartServer', async () => {
            clearBinaryWarnings();
            await stopServer();
            await startServer(context);
            vscode.window.showInformationMessage('svlang language server restarted.');
        }),
        vscode.commands.registerCommand('svlang.copyMcpConfig', async () => {
            const bin =
                vscode.workspace
                    .getConfiguration('svlang')
                    .get<string>('mcp.sdkBinaryPath', 'svlang-cpp')
                    .trim() || 'svlang-cpp';
            const snippet = JSON.stringify(
                {
                    mcpServers: {
                        'svlang-sdk': {
                            command: bin,
                            args: ['mcp']
                        }
                    }
                },
                null,
                2
            );
            await vscode.env.clipboard.writeText(snippet);
            vscode.window.showInformationMessage(
                `Copied svlang-sdk MCP server config (${bin} mcp) to clipboard.`
            );
        })
    );
}
