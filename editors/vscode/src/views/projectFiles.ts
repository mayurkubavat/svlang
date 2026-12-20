/**
 * Explorer View 1: Project & Compile Order tree data provider.
 */

import * as path from 'path';
import * as vscode from 'vscode';
import { openRangeCmd } from '../config';
import { ProjectDirEntry, ProjectInfo } from '../types';

/** Collapsible group node inside the Project & Compile Order view. */
export class ProjectGroupItem extends vscode.TreeItem {
    /**
     * Construct a collapsible project section node.
     *
     * @param label - Section title with item count.
     * @param icon - Codicon identifier.
     * @param children - Child tree items belonging to this section.
     * @param expanded - Whether the group starts expanded.
     */
    constructor(
        label: string,
        icon: string,
        public readonly children: vscode.TreeItem[],
        expanded = false
    ) {
        super(
            label,
            children.length
                ? expanded
                    ? vscode.TreeItemCollapsibleState.Expanded
                    : vscode.TreeItemCollapsibleState.Collapsed
                : vscode.TreeItemCollapsibleState.None
        );
        this.iconPath = new vscode.ThemeIcon(icon);
    }
}

/**
 * TreeDataProvider displaying project targets, top modules, UVM tests,
 * compile order, include directories, filelists, collaterals, and auto-linked libraries.
 */
export class ProjectFilesProvider implements vscode.TreeDataProvider<vscode.TreeItem>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;

    /**
     * Create a Project & Compile Order provider backed by lazy project-info callbacks.
     *
     * @param getProject - Accessor returning the cached {@link ProjectInfo}.
     * @param ensureProject - Callback triggering `svlang/projectInfo` when empty.
     */
    constructor(
        private readonly getProject: () => ProjectInfo | undefined,
        private readonly ensureProject: () => Promise<void>
    ) {}

    /** Trigger a full refresh of the project tree view. */
    refresh(): void {
        this.emitter.fire();
    }

    /** Dispose the internal change-event emitter. */
    dispose(): void {
        this.emitter.dispose();
    }

    /** Return `element` directly as its VS Code TreeItem representation. */
    getTreeItem(element: vscode.TreeItem): vscode.TreeItem {
        return element;
    }

    /**
     * Return root sections or children of a {@link ProjectGroupItem}.
     *
     * @param element - Expanded parent item, or `undefined` for top-level roots.
     * @returns Child tree items.
     */
    async getChildren(element?: vscode.TreeItem): Promise<vscode.TreeItem[]> {
        if (element instanceof ProjectGroupItem) {
            return element.children;
        }
        if (!this.getProject()) {
            await this.ensureProject();
        }
        const p = this.getProject();
        if (!p) {
            const loading = new vscode.TreeItem('Discovering SystemVerilog project...');
            loading.iconPath = new vscode.ThemeIcon('sync~spin');
            return [loading];
        }

        const out: vscode.TreeItem[] = [];
        const modeBanner = new vscode.TreeItem(
            p.mode === 'config'
                ? `${p.autoDiscover === false ? 'Locked ' : ''}Config: ${path.basename(p.configPath ?? 'project.json')}`
                : p.mode === 'filelist'
                    ? `Filelist: ${p.activeFilelists.join(', ')}`
                    : `Auto-Inferred (${p.svFiles} SV files — click Save to export .svlang/)`
        );
        modeBanner.iconPath = new vscode.ThemeIcon(
            p.mode === 'inferred' ? 'sparkle' : p.autoDiscover === false ? 'lock' : 'check'
        );
        modeBanner.command = {
            command: p.mode === 'config' ? 'svlang.openConfig' : 'svlang.projectMenu',
            title: 'Configure Project'
        };
        out.push(modeBanner);

        if (p.targets?.length) {
            const targetItems = p.targets.map(t => {
                const it = new vscode.TreeItem(t.name, vscode.TreeItemCollapsibleState.None);
                const meta = [t.kind.toUpperCase(), t.top ? `top: ${t.top}` : '', t.active ? 'active' : '']
                    .filter(Boolean)
                    .join(' · ');
                it.description = meta;
                it.iconPath = new vscode.ThemeIcon(
                    t.active ? 'pass' : t.kind === 'rtl' ? 'circuit-board' : t.kind === 'fpv' ? 'verified' : 'beaker'
                );
                it.command = {
                    command: 'svlang.selectTarget',
                    title: 'Activate Target',
                    arguments: [t.name]
                };
                return it;
            });
            out.push(new ProjectGroupItem(`Targets (${targetItems.length})`, 'target', targetItems, true));
        }

        if (p.topModules.length || p.uvmTests.length) {
            const topItems: vscode.TreeItem[] = [];
            for (const m of p.topModules) {
                const it = new vscode.TreeItem(m.name, vscode.TreeItemCollapsibleState.None);
                it.description = 'top module';
                it.iconPath = new vscode.ThemeIcon('chip');
                if (m.uri && m.range) {
                    it.command = openRangeCmd(m.uri, m.range, 'Go to Top Module');
                }
                topItems.push(it);
            }
            for (const t of p.uvmTests) {
                const it = new vscode.TreeItem(t.name, vscode.TreeItemCollapsibleState.None);
                it.description = 'uvm_test';
                it.iconPath = new vscode.ThemeIcon('beaker');
                if (t.uri && t.range) {
                    it.command = openRangeCmd(t.uri, t.range, 'Go to UVM Test');
                }
                topItems.push(it);
            }
            out.push(
                new ProjectGroupItem(
                    `Tops & UVM Tests (${topItems.length})`,
                    'symbol-event',
                    topItems,
                    true
                )
            );
        }

        const compileItems = p.compileOrder.map((cu, idx) => {
            const it = new vscode.TreeItem(`${idx + 1}. ${cu.relPath}`, vscode.TreeItemCollapsibleState.None);
            it.description = cu.kind;
            it.iconPath = new vscode.ThemeIcon(
                cu.kind === 'package'
                    ? 'package'
                    : cu.kind === 'interface'
                        ? 'plug'
                        : cu.kind === 'library'
                            ? 'library'
                            : 'file-code'
            );
            it.command = {
                command: 'vscode.open',
                title: 'Open Source File',
                arguments: [vscode.Uri.parse(cu.uri)]
            };
            return it;
        });
        out.push(new ProjectGroupItem(`Compile Order (${compileItems.length})`, 'list-ordered', compileItems, false));

        if (p.includeDirs.length) {
            const incItems = p.includeDirs.map(inc => {
                const it = new vscode.TreeItem(inc.relPath, vscode.TreeItemCollapsibleState.None);
                it.description = '+incdir+';
                it.iconPath = new vscode.ThemeIcon('folder');
                it.tooltip = inc.path;
                return it;
            });
            out.push(new ProjectGroupItem(`Include Dirs (${incItems.length})`, 'folder-library', incItems, false));
        }

        if (p.discoveredFilelists.length) {
            const flItems = p.discoveredFilelists.map(fl => {
                const it = new vscode.TreeItem(fl.relPath, vscode.TreeItemCollapsibleState.None);
                it.description = fl.active ? 'active' : undefined;
                it.iconPath = new vscode.ThemeIcon(fl.active ? 'pass' : 'file-text');
                it.command = {
                    command: 'vscode.open',
                    title: 'Open Filelist',
                    arguments: [vscode.Uri.parse(fl.uri)]
                };
                return it;
            });
            out.push(new ProjectGroupItem(`Filelists (${flItems.length})`, 'files', flItems, false));
        }

        if (p.collaterals) {
            const colItems: vscode.TreeItem[] = [];
            const pushCols = (entries: ProjectDirEntry[] | undefined, badge: string, icon: string) => {
                for (const c of entries ?? []) {
                    const it = new vscode.TreeItem(c.relPath, vscode.TreeItemCollapsibleState.None);
                    it.description = badge;
                    it.iconPath = new vscode.ThemeIcon(icon);
                    it.command = {
                        command: 'vscode.open',
                        title: `Open ${badge} File`,
                        arguments: [vscode.Uri.parse(c.uri)]
                    };
                    colItems.push(it);
                }
            };
            pushCols(p.collaterals.rdl, 'SystemRDL', 'table');
            pushCols(p.collaterals.ipxact, 'IP-XACT', 'file-code');
            pushCols(p.collaterals.sdc, 'SDC', 'watch');
            pushCols(p.collaterals.upf, 'UPF/CPF', 'zap');
            if (colItems.length) {
                out.push(
                    new ProjectGroupItem(`Hardware Collaterals (${colItems.length})`, 'circuit-board', colItems, true)
                );
            }
        }

        if (p.autoLinkedLibraries.length) {
            const libItems = p.autoLinkedLibraries.map(lib => {
                const it = new vscode.TreeItem(lib.label, vscode.TreeItemCollapsibleState.None);
                it.description = `${lib.fileCount} files · ${lib.path}`;
                it.iconPath = new vscode.ThemeIcon('library');
                it.tooltip = lib.path;
                return it;
            });
            out.push(new ProjectGroupItem(`Auto-Linked Libraries (${libItems.length})`, 'library', libItems, false));
        }

        return out;
    }
}
