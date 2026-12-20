/**
 * Explorer View 2: RTL module and interface instantiation hierarchy provider.
 */

import * as vscode from 'vscode';
import { LanguageClient } from 'vscode-languageclient/node';
import { openRangeCmd } from '../config';
import { RtlNode, ServerStatus } from '../types';

/** Tree item representing an RTL module or interface instance. */
export class RtlTreeItem extends vscode.TreeItem {
    /**
     * Construct an RTL hierarchy tree node.
     *
     * @param node - RTL hierarchy node payload returned by `svlang/rtlHierarchy`.
     * @param ancestors - Ancestor module names tracked to prevent recursive cycles.
     */
    constructor(
        public readonly node: RtlNode,
        public readonly ancestors: string[]
    ) {
        const isRoot = ancestors.length <= 1 && node.instanceName === node.moduleName;
        const label = isRoot ? node.moduleName : `${node.instanceName} : ${node.moduleName}`;
        const expandable = Boolean(node.hasChildren ?? node.children?.length);
        super(
            label,
            expandable
                ? vscode.TreeItemCollapsibleState.Collapsed
                : vscode.TreeItemCollapsibleState.None
        );
        this.description = isRoot ? node.kind : undefined;
        this.iconPath = new vscode.ThemeIcon(node.kind === 'interface' ? 'plug' : isRoot ? 'chip' : 'symbol-module');
        const targetUri = isRoot ? node.definitionUri : node.uri;
        const r = isRoot ? node.definitionRange : node.range;
        this.command = openRangeCmd(targetUri, r, 'Go to Module / Instance');
        this.tooltip = `${node.kind} ${node.moduleName}`;
    }
}

/** Lazy-loaded TreeDataProvider for the RTL Hierarchy Explorer view. */
export class RtlHierarchyProvider implements vscode.TreeDataProvider<vscode.TreeItem>, vscode.Disposable {
    private readonly emitter = new vscode.EventEmitter<vscode.TreeItem | undefined | void>();
    readonly onDidChangeTreeData = this.emitter.event;

    /**
     * Create an RTL hierarchy provider wired to the active LSP client session.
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

    /** Trigger a refresh of the RTL hierarchy tree. */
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
     * Load root top modules or child instances on demand via `svlang/rtlHierarchy`.
     *
     * @param element - Expanded parent node, or `undefined` for top-level roots.
     * @returns Child tree items.
     */
    async getChildren(element?: vscode.TreeItem): Promise<vscode.TreeItem[]> {
        const client = this.getClient();
        if (!client) {
            return [];
        }
        if (element instanceof RtlTreeItem) {
            if (element.node.children?.length) {
                return element.node.children.map(c => new RtlTreeItem(c, [...element.ancestors, c.moduleName]));
            }
            if (!element.node.hasChildren) {
                return [];
            }
            try {
                const res = await client.sendRequest<{ children: RtlNode[] }>('svlang/rtlHierarchy', {
                    moduleName: element.node.moduleName,
                    activeUri: element.node.definitionUri,
                    ancestors: element.ancestors
                });
                return (res?.children ?? []).map(c => new RtlTreeItem(c, [...element.ancestors, c.moduleName]));
            } catch {
                return [];
            }
        }
        try {
            const res = await client.sendRequest<{ roots: RtlNode[] }>('svlang/rtlHierarchy', {
                activeUri: this.activeUri()
            });
            const roots = res?.roots ?? [];
            if (!roots.length) {
                const indexing = this.getStatus().state === 'indexing';
                const empty = new vscode.TreeItem(
                    indexing ? 'Indexing workspace RTL modules...' : 'No RTL modules indexed in workspace'
                );
                empty.iconPath = new vscode.ThemeIcon(indexing ? 'sync~spin' : 'info');
                return [empty];
            }
            return roots.map(r => new RtlTreeItem(r, [r.moduleName]));
        } catch {
            return [];
        }
    }
}
