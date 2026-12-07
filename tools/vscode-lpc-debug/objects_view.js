// "LPC Objects" view (src/debugger/DESIGN.md section 10 / 18.6): the driver's
// loaded objects, browsable while the mud is RUNNING, over the driver's
// custom `fluffos_objects` / `fluffos_object` DAP requests.
//
// `vscode` is passed in rather than required so tools/dap-smoke.js can drive
// this exact provider against a real driver with a stub of the few vscode
// classes it uses.

'use strict';

const PAGE = 200;

function createObjectsView(vscode, options) {
  // options.session(): the active fluffos DebugSession, or undefined.
  // options.toLocal(path): mudlib path -> local file path (or undefined).
  const changed = new vscode.EventEmitter();
  const state = { filter: '', pinned: false, timer: null, shown: PAGE };

  const item = (label, collapsible, extra) => {
    const t = new vscode.TreeItem(
      label,
      collapsible ? vscode.TreeItemCollapsibleState.Collapsed : vscode.TreeItemCollapsibleState.None
    );
    return Object.assign(t, extra || {});
  };

  const openCommand = (remotePath) => {
    const local = remotePath && options.toLocal ? options.toLocal(remotePath) : undefined;
    return local
      ? { command: 'vscode.open', title: 'Open Source', arguments: [vscode.Uri.file(local)] }
      : undefined;
  };

  async function request(command, args) {
    const session = options.session();
    if (!session) return undefined;
    try {
      return await session.customRequest(command, args);
    } catch (e) {
      return { error: String((e && e.message) || e) };
    }
  }

  const provider = {
    onDidChangeTreeData: changed.event,

    getTreeItem(node) {
      return node.item;
    },

    async getChildren(node) {
      if (!node) {
        const body = await request('fluffos_objects', { filter: state.filter, start: 0, count: state.shown });
        if (!body) {
          return [{ item: item('Not attached to a FluffOS driver', false) }];
        }
        if (body.error) {
          return [{ item: item(`Error: ${body.error}`, false) }];
        }
        const nodes = (body.objects || []).map((o) => ({
          kind: 'object',
          name: o.name,
          item: item(o.name, true, {
            description: o.clone ? 'clone' : '',
            tooltip: `${o.name}\nprogram ${o.program}`,
            contextValue: 'lpcObject',
            iconPath: new vscode.ThemeIcon(o.clone ? 'symbol-variable' : 'symbol-class'),
          }),
        }));
        if (body.total > nodes.length) {
          nodes.push({
            kind: 'more',
            item: item(`${body.total - nodes.length} more...`, false, {
              command: { command: 'fluffos.objects.more', title: 'Show more' },
            }),
          });
        }
        if (!nodes.length) {
          nodes.push({ item: item(state.filter ? `No objects match "${state.filter}"` : 'No objects', false) });
        }
        return nodes;
      }
      if (node.kind === 'object') {
        const info = await request('fluffos_object', { name: node.name });
        if (!info || info.error || !info.found) {
          return [{ item: item(info && info.error ? `Error: ${info.error}` : 'Destructed', false) }];
        }
        const out = [
          {
            item: item(`program ${info.program}`, false, {
              command: openCommand(info.program),
              iconPath: new vscode.ThemeIcon('file-code'),
            }),
          },
        ];
        if ((info.inherits || []).length) {
          out.push({
            kind: 'list',
            children: info.inherits.map((p) => ({
              item: item(p, false, { command: openCommand(p), iconPath: new vscode.ThemeIcon('file-code') }),
            })),
            item: item(`inherits (${info.inherits.length})`, true),
          });
        }
        out.push({
          kind: 'list',
          children: (info.variables || []).map((v) => ({
            item: item(v.name, false, { description: `${v.value}`, tooltip: `${v.type} ${v.name} = ${v.value}` }),
          })),
          item: item(`variables (${(info.variables || []).length})`, true),
        });
        return out;
      }
      if (node.kind === 'list') {
        return node.children;
      }
      return [];
    },
  };

  const view = {
    provider,
    refresh() {
      changed.fire(undefined);
    },
    setFilter(filter) {
      state.filter = filter || '';
      state.shown = PAGE;
      view.refresh();
    },
    get filter() {
      return state.filter;
    },
    more() {
      state.shown += PAGE;
      view.refresh();
    },
    // Pinned: refresh every `ms` while a session is active (values change
    // while the mud runs; a stopped event alone would miss that).
    setPinned(pinned, ms) {
      state.pinned = !!pinned;
      if (state.timer) clearInterval(state.timer);
      state.timer = state.pinned ? setInterval(() => view.refresh(), ms || 2000) : null;
    },
    get pinned() {
      return state.pinned;
    },
    dispose() {
      view.setPinned(false);
      changed.dispose && changed.dispose();
    },
  };
  return view;
}

module.exports = { createObjectsView };
