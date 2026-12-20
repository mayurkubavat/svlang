/**
 * Explorer View 3: UVM testbench component hierarchy provider.
 */

import * as vscode from 'vscode';
import { LanguageClient } from 'vscode-languageclient/node';
import { openRangeCmd } from '../config';
import { ServerStatus, UvmNode } from '../types';

/**
 * Map a UVM component role string to an appropriate VS Code codicon name.
 *
 * @param role - UVM component role (for example `"uvm_driver"` or `"uvm_env"`).
 * @returns Codicon identifier.
 */
function uvmRoleIcon(role: string): string {
    switch (role) {
        case 'uvm_test':
            return 'beaker';
        case 'uvm_env':
            return 'layers';
        case 'uvm_agent':
            return 'organization';
        case 'uvm_driver':
            return 'play-circle';
        case 'uvm_monitor':
            return 'eye';
        case 'uvm_sequencer':
            return 'list-ordered';
        case 'uvm_scoreboard':
            return 'checklist';
        case 'uvm_reg_block':
            return 'table';
        default:
            return 'symbol-class';
    }
}

/** Tree item representing a UVM component instance in the testbench tree. */
export class UvmTreeItem extends vscode.TreeItem {
    /**
     * Construct a UVM hierarchy node.
     *
     * @param node - UVM component payload returned by `svlang/uvmHierarchy`.
     * @param isRoot - `true` for root test/env nodes.
     */
    constructor(
        public readonly node: UvmNode,
        isRoot: boolean
    ) {
        const label =
            isRoot && node.instanceName === node.className
                ? node.className
                : `${node.instanceName} : ${node.className}`;
        super(
            label,
            node.children?.length
                ? vscode.TreeItemCollapsibleState.Expanded
                : vscode.TreeItemCollapsibleState.None
        );
        this.description = node.role;
        this.iconPath = new vscode.ThemeIcon(uvmRoleIcon(node.role));
        this.command = openRangeCmd(
            isRoot ? node.definitionUri : node.uri,
            isRoot ? node.definitionRange : node.range,
            'Go to UVM Component'
        );
        this.tooltip = `${node.role} ${node.className}`;
    }
}

/** TreeDataProvider for the UVM Hierarchy Explorer view. */
export class UvmHierarchyProvider implements vscode.TreeDataProvider<vscode.TreeItem>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;

    /**
     * Create a UVM hierarchy provider backed by the active LSP client session.
     *
     * @param getClient - Accessor returning the live {@link LanguageClient}.
     * @param getStatus - Accessor returning the latest {@link ServerStatus}.
     * @param activeUri - Callback returning the active SystemVerilog document URI.
     */
    constructor(
        private readonly getClient: () => LanguageClient | undefined,
        private readonly getStatus: () => ServerStatus,
        private readonly activeUri: () => string
    ) {}

    /** Trigger a refresh of the UVM hierarchy tree. */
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
     * Return child UVM components or query root trees via `svlang/uvmHierarchy`.
     *
     * @param element - Expanded parent item, or `undefined` for roots.
     * @returns Child tree items.
     */
    async getChildren(element?: vscode.TreeItem): Promise<vscode.TreeItem[]> {
        if (element instanceof UvmTreeItem) {
            return (element.node.children ?? []).map(c => new UvmTreeItem(c, false));
        }
        const client = this.getClient();
        if (!client) {
            return [];
        }
        try {
            const res = await client.sendRequest<{ roots: UvmNode[] }>('svlang/uvmHierarchy', {
                activeUri: this.activeUri()
            });
            const roots = res?.roots ?? [];
            if (!roots.length) {
                const indexing = this.getStatus().state === 'indexing';
                const empty = new vscode.TreeItem(
                    indexing ? 'Indexing UVM testbench classes...' : 'No UVM components indexed in workspace'
                );
                empty.iconPath = new vscode.ThemeIcon(indexing ? 'sync~spin' : 'info');
                return [empty];
            }
            return roots.map(r => new UvmTreeItem(r, true));
        } catch {
            return [];
        }
    }
}
