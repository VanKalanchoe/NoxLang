// Zero-dependency VS Code client connecting directly to `noxlang lsp` over stdio.
const vscode = require("vscode");
const { spawn } = require("child_process");
const path = require("path");
const fs = require("fs");
const os = require("os");

let lspProcess = null;
let tempLspExe = null;
let nextRequestId = 1;
const pendingRequests = new Map();
let readBuffer = Buffer.alloc(0);
let diagnosticCollection = null;

function resolveExecutable() {
  const cfg = vscode.workspace.getConfiguration("noxlang");
  const configured = cfg.get("executablePath", "noxlang");
  if (configured && configured !== "noxlang") {
    return configured;
  }

  // 1. Check current workspace build outputs (Ninja, VS Release, VS Debug)
  const folders = vscode.workspace.workspaceFolders;
  if (folders && folders.length > 0) {
    const root = folders[0].uri.fsPath;
    const candidates = [
      path.join(root, "build-release", "noxlang.exe"),
      path.join(root, "build-release", "noxlang"),
      path.join(root, "build", "noxlang.exe"),
      path.join(root, "build", "Release", "noxlang.exe"),
      path.join(root, "build", "Debug", "noxlang.exe"),
      path.join(root, "build", "noxlang")
    ];
    for (const c of candidates) {
      if (fs.existsSync(c)) return c;
    }
  }

  // 2. Check path saved automatically by scripts/install_vscode_extension.bat/.sh
  const savedPathFile = path.join(__dirname, "noxlang_path.txt");
  if (fs.existsSync(savedPathFile)) {
    const saved = fs.readFileSync(savedPathFile, "utf8").trim();
    if (saved && fs.existsSync(saved)) {
      return saved;
    }
  }

  // 3. Fall back to `noxlang` on system PATH
  return "noxlang";
}

function sendRaw(obj) {
  if (!lspProcess || !lspProcess.stdin.writable) return;
  const json = JSON.stringify(obj);
  const header = `Content-Length: ${Buffer.byteLength(json, "utf8")}\r\n\r\n`;
  lspProcess.stdin.write(header + json, "utf8");
}

function sendRequest(method, params) {
  const id = nextRequestId++;
  return new Promise((resolve) => {
    pendingRequests.set(id, resolve);
    sendRaw({ jsonrpc: "2.0", id, method, params });
  });
}

function sendNotification(method, params) {
  sendRaw({ jsonrpc: "2.0", method, params });
}

function handleMessage(msg) {
  if (msg.id !== undefined && pendingRequests.has(msg.id)) {
    const resolve = pendingRequests.get(msg.id);
    pendingRequests.delete(msg.id);
    resolve(msg.result);
    return;
  }
  if (msg.method === "textDocument/publishDiagnostics" && diagnosticCollection) {
    const uri = vscode.Uri.parse(msg.params.uri);
    const diags = (msg.params.diagnostics || []).map((d) => {
      const range = new vscode.Range(
        d.range.start.line,
        d.range.start.character,
        d.range.end.line,
        Math.max(d.range.end.character, d.range.start.character + 1)
      );
      const sev =
        d.severity === 1
          ? vscode.DiagnosticSeverity.Error
          : d.severity === 2
          ? vscode.DiagnosticSeverity.Warning
          : vscode.DiagnosticSeverity.Information;
      const diag = new vscode.Diagnostic(range, d.message, sev);
      diag.source = "noxlang";
      return diag;
    });
    diagnosticCollection.set(uri, diags);
  }
}

function onStdoutData(chunk) {
  readBuffer = Buffer.concat([readBuffer, chunk]);
  while (true) {
    const sep = readBuffer.indexOf("\r\n\r\n");
    if (sep === -1) break;
    const headerStr = readBuffer.slice(0, sep).toString("ascii");
    const match = /Content-Length:\s*(\d+)/i.exec(headerStr);
    if (!match) {
      readBuffer = readBuffer.slice(sep + 4);
      continue;
    }
    const len = parseInt(match[1], 10);
    if (readBuffer.length < sep + 4 + len) break;
    const body = readBuffer.slice(sep + 4, sep + 4 + len).toString("utf8");
    readBuffer = readBuffer.slice(sep + 4 + len);
    try {
      handleMessage(JSON.parse(body));
    } catch (_) {}
  }
}

function activate(context) {
  diagnosticCollection = vscode.languages.createDiagnosticCollection("noxlang");
  context.subscriptions.push(diagnosticCollection);

  let exe = resolveExecutable();
  // On Windows, copy noxlang.exe to a temp file before spawning so VS Code never locks build\noxlang.exe during C++ rebuilds!
  if (process.platform === "win32" && fs.existsSync(exe)) {
    try {
      tempLspExe = path.join(os.tmpdir(), `noxlang-lsp-${process.pid}.exe`);
      fs.copyFileSync(exe, tempLspExe);
      exe = tempLspExe;
    } catch (_) {
      tempLspExe = null;
    }
  }
  lspProcess = spawn(exe, ["lsp"], { stdio: ["pipe", "pipe", "pipe"] });
  lspProcess.stdout.on("data", onStdoutData);
  lspProcess.on("error", (err) => {
    vscode.window.showWarningMessage(`NoxLang LSP could not start (${exe}): ${err.message}`);
  });

  sendRequest("initialize", { processId: process.pid, rootUri: null, capabilities: {} }).then(() => {
    sendNotification("initialized", {});
    for (const doc of vscode.workspace.textDocuments) {
      if (doc.languageId === "noxl") {
        sendNotification("textDocument/didOpen", {
          textDocument: { uri: doc.uri.toString(), languageId: "noxl", version: doc.version, text: doc.getText() }
        });
      }
    }
  });

  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument((doc) => {
      if (doc.languageId === "noxl") {
        sendNotification("textDocument/didOpen", {
          textDocument: { uri: doc.uri.toString(), languageId: "noxl", version: doc.version, text: doc.getText() }
        });
      }
    }),
    vscode.workspace.onDidChangeTextDocument((e) => {
      if (e.document.languageId === "noxl") {
        sendNotification("textDocument/didChange", {
          textDocument: { uri: e.document.uri.toString(), version: e.document.version },
          contentChanges: [{ text: e.document.getText() }]
        });
      }
    }),
    vscode.workspace.onDidCloseTextDocument((doc) => {
      if (doc.languageId === "noxl") {
        sendNotification("textDocument/didClose", { textDocument: { uri: doc.uri.toString() } });
      }
    }),
    vscode.languages.registerHoverProvider("noxl", {
      async provideHover(doc, pos) {
        const res = await sendRequest("textDocument/hover", {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character }
        });
        if (!res || !res.contents || !res.contents.value) return null;
        return new vscode.Hover(new vscode.MarkdownString(res.contents.value));
      }
    }),
    vscode.languages.registerDefinitionProvider("noxl", {
      async provideDefinition(doc, pos) {
        const res = await sendRequest("textDocument/definition", {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character }
        });
        if (!res || !res.uri || !res.range) return null;
        const r = new vscode.Range(
          res.range.start.line,
          res.range.start.character,
          res.range.end.line,
          res.range.end.character
        );
        return new vscode.Location(vscode.Uri.parse(res.uri), r);
      }
    }),
    vscode.languages.registerReferenceProvider("noxl", {
      async provideReferences(doc, pos) {
        const res = await sendRequest("textDocument/references", {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character },
          context: { includeDeclaration: true }
        });
        return (res || []).map((loc) => {
          const r = new vscode.Range(
            loc.range.start.line,
            loc.range.start.character,
            loc.range.end.line,
            loc.range.end.character
          );
          return new vscode.Location(vscode.Uri.parse(loc.uri), r);
        });
      }
    }),
    vscode.languages.registerDocumentSymbolProvider("noxl", {
      async provideDocumentSymbols(doc) {
        const res = await sendRequest("textDocument/documentSymbol", {
          textDocument: { uri: doc.uri.toString() }
        });
        return (res || []).map((s) => {
          const r = new vscode.Range(s.range.start.line, s.range.start.character, s.range.end.line, s.range.end.character);
          return new vscode.DocumentSymbol(s.name, "", s.kind, r, r);
        });
      }
    }),
    vscode.languages.registerCompletionItemProvider(
      "noxl",
      {
        async provideCompletionItems(doc, pos) {
          const res = await sendRequest("textDocument/completion", {
            textDocument: { uri: doc.uri.toString() },
            position: { line: pos.line, character: pos.character }
          });
          return (res || []).map((it) => {
            const ci = new vscode.CompletionItem(it.label, it.kind);
            ci.detail = it.detail;
            return ci;
          });
        }
      },
      ".", ":", "@", "<"
    ),
    vscode.languages.registerDocumentFormattingEditProvider("noxl", {
      async provideDocumentFormattingEdits(doc) {
        const res = await sendRequest("textDocument/formatting", {
          textDocument: { uri: doc.uri.toString() },
          options: { tabSize: 4, insertSpaces: true }
        });
        return (res || []).map((e) => {
          const r = new vscode.Range(e.range.start.line, e.range.start.character, e.range.end.line, e.range.end.character);
          return vscode.TextEdit.replace(r, e.newText);
        });
      }
    }),
    vscode.languages.registerSignatureHelpProvider(
      "noxl",
      {
        async provideSignatureHelp(doc, pos) {
          const res = await sendRequest("textDocument/signatureHelp", {
            textDocument: { uri: doc.uri.toString() },
            position: { line: pos.line, character: pos.character }
          });
          if (!res || !res.signatures || res.signatures.length === 0) return null;
          const help = new vscode.SignatureHelp();
          help.signatures = res.signatures.map((s) => {
            const info = new vscode.SignatureInformation(s.label);
            info.parameters = (s.parameters || []).map((p) => new vscode.ParameterInformation(p.label));
            return info;
          });
          help.activeSignature = res.activeSignature || 0;
          help.activeParameter = res.activeParameter || 0;
          return help;
        }
      },
      "(", ","
    ),
    vscode.languages.registerRenameProvider("noxl", {
      async provideRenameEdits(doc, pos, newName) {
        const res = await sendRequest("textDocument/rename", {
          textDocument: { uri: doc.uri.toString() },
          position: { line: pos.line, character: pos.character },
          newName
        });
        if (!res || !res.changes) return null;
        const edit = new vscode.WorkspaceEdit();
        for (const [uriStr, edits] of Object.entries(res.changes)) {
          const uri = vscode.Uri.parse(uriStr);
          for (const e of edits) {
            const r = new vscode.Range(e.range.start.line, e.range.start.character, e.range.end.line, e.range.end.character);
            edit.replace(uri, r, e.newText);
          }
        }
        return edit;
      }
    }),
    vscode.debug.registerDebugAdapterDescriptorFactory("noxlang", {
      createDebugAdapterDescriptor() {
        return new vscode.DebugAdapterExecutable(resolveExecutable(), ["dap"]);
      }
    })
  );
}

function deactivate() {
  if (lspProcess) {
    sendNotification("exit", null);
    lspProcess.kill();
    lspProcess = null;
  }
  if (tempLspExe) {
    try { fs.unlinkSync(tempLspExe); } catch (_) {}
    tempLspExe = null;
  }
}

module.exports = { activate, deactivate };
