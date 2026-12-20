/**
 * Dual status bar controller managing the Project pill and Linter status pill.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import { effectiveTrigger, isSvDocument } from './config';
import { ProjectInfo, ServerStatus } from './types';

/**
 * Manages visibility, text, icons, and command-scoped tooltips for the two
 * svlang status bar items.
 */
export class StatusBarController implements vscode.Disposable {
    private readonly projectItem: vscode.StatusBarItem;
    private readonly linterItem: vscode.StatusBarItem;

    /**
     * Create and bind both status bar items to their respective quick-pick menus.
     */
    constructor() {
        this.projectItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Right, 101);
        this.projectItem.command = 'svlang.projectMenu';
        this.linterItem = vscode.window.createStatusBarItem(vscode.StatusBarAlignment.Right, 100);
        this.linterItem.command = 'svlang.openMenu';
    }

    /**
     * Show or hide both status bar items according to `svlang.statusBar.show`.
     */
    updateVisibility(): void {
        const mode = vscode.workspace.getConfiguration('svlang').get<string>('statusBar.show', 'whenSvOpen');
        if (mode === 'never') {
            this.linterItem.hide();
            this.projectItem.hide();
            return;
        }
        if (mode === 'always' || isSvDocument(vscode.window.activeTextEditor?.document)) {
            this.projectItem.show();
            this.linterItem.show();
        } else {
            this.projectItem.hide();
            this.linterItem.hide();
        }
    }

    /**
     * Refresh the project status bar pill from the latest `svlang/projectInfo` snapshot.
     *
     * @param project - Latest project metadata, or `undefined` while discovering.
     */
    updateProject(project: ProjectInfo | undefined): void {
        if (!project) {
            this.projectItem.text = '$(chip) Auto Project';
            this.projectItem.tooltip = 'Click to configure or materialize svlang project files';
            return;
        }
        const topHint = project.topModules[0]?.name ?? project.uvmTests[0]?.name ?? project.projectName;
        const targetBadge = project.activeTarget ? ` [${project.activeTarget}]` : '';
        if (project.mode === 'config') {
            const icon = project.autoDiscover === false ? '$(lock)' : '$(chip)';
            const cfgBase = project.configPath ? path.basename(project.configPath) : 'project.json';
            this.projectItem.text = `${icon} ${topHint}${targetBadge} · ${cfgBase}`;
        } else if (project.mode === 'filelist' && project.activeFilelists.length) {
            this.projectItem.text = `$(chip) ${path.basename(project.activeFilelists[0])}${targetBadge}`;
        } else {
            this.projectItem.text = `$(chip) ${topHint}${targetBadge} (Auto · ${project.svFiles})`;
        }

        const tip = new vscode.MarkdownString(undefined, true);
        tip.isTrusted = {
            enabledCommands: ['svlang.selectTarget', 'svlang.saveAutoProject', 'svlang.projectMenu']
        };
        tip.supportThemeIcons = true;
        tip.appendMarkdown(`**svlang Project** — \`${project.projectName}\`\n\n`);
        tip.appendMarkdown(
            `- **Mode**: \`${project.mode}\`${
                project.autoDiscover === false ? ' (`auto_discover: false` — locked pre-configured `.svlang`)' : ''
            } (${project.svFiles} SV files, ${project.includeDirs.length} \`+incdir+\` dirs)\n`
        );
        if (project.activeTarget || project.targets?.length) {
            tip.appendMarkdown(
                `- **Active Target**: \`${project.activeTarget ?? 'auto'}\` (${
                    project.targets?.map(t => t.name).join(', ') || 'default'
                })\n`
            );
        }
        if (project.activeFilelists.length) {
            tip.appendMarkdown(`- **Active Filelist(s)**: \`${project.activeFilelists.join(', ')}\`\n`);
        }
        if (project.topModules.length) {
            tip.appendMarkdown(
                `- **Top Modules**: \`${project.topModules.slice(0, 4).map(t => t.name).join(', ')}\`\n`
            );
        }
        if (project.uvmTests.length) {
            tip.appendMarkdown(
                `- **UVM Tests**: \`${project.uvmTests.slice(0, 4).map(t => t.name).join(', ')}\`\n`
            );
        }
        if (project.defines.length) {
            tip.appendMarkdown(`- **Defines**: \`${project.defines.join(', ')}\`\n`);
        }
        tip.appendMarkdown(
            `\n[$(target) Switch Target](command:svlang.selectTarget) · [$(save) Save .svlang/project.json](command:svlang.saveAutoProject) · [$(gear) Project Menu](command:svlang.projectMenu)`
        );
        this.projectItem.tooltip = tip;
    }

    /**
     * Refresh both the project and linter status bar pills from server state.
     *
     * @param status - Latest `svlang/status` snapshot.
     * @param project - Latest `svlang/projectInfo` snapshot.
     */
    updateStatus(status: ServerStatus, project: ProjectInfo | undefined): void {
        this.updateProject(project);
        const st = status.state;
        const errs = status.errors ?? 0;
        const warns = status.warnings ?? 0;
        const preset =
            st !== 'syntax' && status.preset && status.preset !== 'default'
                ? ` · ${status.preset}`
                : '';

        const trigger = effectiveTrigger();
        const mode = trigger === 'off' ? 'Lint on demand' : trigger === 'onSave' ? 'Lint on save' : 'Lint on type';
        if (st === 'indexing' || st === 'linting') {
            this.linterItem.text = `$(sync~spin) svlang`;
            this.linterItem.backgroundColor = undefined;
        } else if (st === 'error') {
            this.linterItem.text = `$(error) svlang`;
            this.linterItem.backgroundColor = new vscode.ThemeColor('statusBarItem.errorBackground');
        } else if (st === 'off') {
            this.linterItem.text = `$(circle-slash) svlang · off`;
            this.linterItem.backgroundColor = undefined;
        } else if (st === 'standalone') {
            this.linterItem.text = errs > 0 ? `$(error) svlang · ${errs}` : `$(svlang-logo) svlang · standalone`;
            this.linterItem.backgroundColor = undefined;
        } else if (errs > 0) {
            this.linterItem.text = `$(error) svlang · ${errs}${preset}`;
            this.linterItem.backgroundColor = undefined;
        } else if (warns > 0) {
            this.linterItem.text = `$(warning) svlang · ${warns}${preset}`;
            this.linterItem.backgroundColor = undefined;
        } else {
            this.linterItem.text = `$(svlang-logo) svlang${preset}`;
            this.linterItem.backgroundColor = undefined;
        }
        if (st === 'syntax' || st === 'ready') {
            this.linterItem.text += ` · ${mode}`;
        }

        const tip = new vscode.MarkdownString(undefined, true);
        tip.isTrusted = {
            enabledCommands: ['svlang.lintNow', 'svlang.lintProject', 'svlang.openMenu']
        };
        tip.appendMarkdown(`**svlang** — IEEE 1800-2023 Language Server & 478-Rule Linter\n\n`);
        if (st === 'syntax') {
            tip.appendMarkdown(`- **Mode**: Auto-Browsing + IEEE 1800 Syntax/Semantics (\`auto-lint: off\`)\n`);
        } else {
            tip.appendMarkdown(
                `- **State**: \`${st}\` (trigger: \`${trigger}\`, preset: \`${status.preset || 'default'}\`)\n`
            );
        }
        tip.appendMarkdown(
            `- **Config**: ${
                status.hasConfig
                    ? `\`${status.configPath ?? '.svlang/project.json'}\``
                    : '_Zero-Config AutoProject_'
            }\n`
        );
        tip.appendMarkdown(
            `\n[Lint Open Files → Problems](command:svlang.lintNow) · [Lint Project → Triage](command:svlang.lintProject) · [Menu](command:svlang.openMenu)`
        );
        this.linterItem.tooltip = tip;
    }

    /**
     * Dispose both underlying VS Code status bar items.
     */
    dispose(): void {
        this.projectItem.dispose();
        this.linterItem.dispose();
    }
}
