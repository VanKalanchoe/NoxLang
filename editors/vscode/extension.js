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
let outputChannel = null;
const changeDebounceTimers = new Map();

function flushDocumentChange(doc) {
  const key = doc.uri.toString();
  if (changeDebounceTimers.has(key)) {
    clearTimeout(changeDebounceTimers.get(key));
    changeDebounceTimers.delete(key);
  }
  sendNotification("textDocument/didChange", {
    textDocument: { uri: key, version: doc.version },
    contentChanges: [{ text: doc.getText() }]
  });
}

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
  if (!lspProcess || !lspProcess.stdin.writable) {
    return Promise.resolve(null);
  }
  const id = nextRequestId++;
  return new Promise((resolve) => {
    const timer = setTimeout(() => {
      if (pendingRequests.has(id)) {
        pendingRequests.delete(id);
        resolve(null);
      }
    }, 5000);
    pendingRequests.set(id, (result) => {
      clearTimeout(timer);
      resolve(result);
    });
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
  outputChannel = vscode.window.createOutputChannel("NoxLang");
  context.subscriptions.push(diagnosticCollection, outputChannel);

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
  outputChannel.appendLine(`Starting NoxLang LSP: ${exe} lsp`);
  lspProcess = spawn(exe, ["lsp"], { stdio: ["pipe", "pipe", "pipe"] });
  lspProcess.stdout.on("data", onStdoutData);
  lspProcess.stderr.on("data", (chunk) => {
    if (outputChannel) outputChannel.append(chunk.toString("utf8"));
  });
  lspProcess.on("exit", (code) => {
    if (outputChannel) outputChannel.appendLine(`NoxLang LSP exited with code ${code}`);
    for (const [, resolve] of pendingRequests) resolve(null);
    pendingRequests.clear();
  });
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
        // Debounce diagnostics by 450ms so red squiggles wait until you finish typing / picking autocomplete
        const doc = e.document;
        const key = doc.uri.toString();
        if (changeDebounceTimers.has(key)) {
          clearTimeout(changeDebounceTimers.get(key));
        }
        changeDebounceTimers.set(
          key,
          setTimeout(() => {
            changeDebounceTimers.delete(key);
            sendNotification("textDocument/didChange", {
              textDocument: { uri: key, version: doc.version },
              contentChanges: [{ text: doc.getText() }]
            });
          }, 450)
        );
      }
    }),
    vscode.workspace.onDidCloseTextDocument((doc) => {
      if (doc.languageId === "noxl") {
        const key = doc.uri.toString();
        if (changeDebounceTimers.has(key)) {
          clearTimeout(changeDebounceTimers.get(key));
          changeDebounceTimers.delete(key);
        }
        sendNotification("textDocument/didClose", { textDocument: { uri: key } });
      }
    }),
    vscode.languages.registerHoverProvider("noxl", {
      async provideHover(doc, pos) {
        flushDocumentChange(doc);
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
        flushDocumentChange(doc);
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
        flushDocumentChange(doc);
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
          // Send live buffer directly in completion params without triggering premature diagnostics!
          const res = await sendRequest("textDocument/completion", {
            textDocument: { uri: doc.uri.toString() },
            position: { line: pos.line, character: pos.character },
            text: doc.getText()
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
        flushDocumentChange(doc);
        const res = await sendRequest("textDocument/formatting", {
          textDocument: { uri: doc.uri.toString() },
          options: { tabSize: 4, insertSpaces: true }
        });
        if (!res || res.length === 0) return [];
        const fullRange = new vscode.Range(
          0,
          0,
          doc.lineCount - 1,
          doc.lineAt(doc.lineCount - 1).text.length
        );
        return [vscode.TextEdit.replace(fullRange, res[0].newText)];
      }
    }),
    // Auto-format on Enter (`\n`) and `}`: automatically moves `{` onto its own next line (Allman style)
    vscode.languages.registerOnTypeFormattingEditProvider(
      "noxl",
      {
        provideOnTypeFormattingEdits(doc, pos, ch) {
          if (ch === "\n" && pos.line > 0) {
            const prevLine = doc.lineAt(pos.line - 1);
            const prevText = prevLine.text;
            // Match code ending with `{` (not standalone `{`, not comment, not `map {`)
            const trimmed = prevText.trim();
            if (
              trimmed.length > 1 &&
              trimmed.endsWith("{") &&
              !trimmed.startsWith("//") &&
              !trimmed.startsWith("/*") &&
              !/\bmap\s*\{$/.test(trimmed)
            ) {
              // Ensure `{` is not balanced with `}` on the same line
              let opens = 0;
              let inStr = false;
              for (let i = 0; i < prevText.length; i++) {
                const c = prevText[i];
                if (inStr) {
                  if (c === "\\") i++;
                  else if (c === '"') inStr = false;
                } else if (c === '"') {
                  inStr = true;
                } else if (c === "/" && prevText[i + 1] === "/") {
                  break;
                } else if (c === "{") {
                  opens++;
                } else if (c === "}") {
                  opens--;
                }
              }
              if (opens > 0) {
                const baseIndent = prevText.match(/^\s*/)[0];
                const braceIdx = prevText.lastIndexOf("{");
                const header = prevText.slice(0, braceIdx).replace(/\s+$/, "");
                const curLine = doc.lineAt(pos.line);
                const curText = curLine.text;
                const edits = [];
                // Replace `header {` on prevLine with `header\n<baseIndent>{`
                edits.push(
                  vscode.TextEdit.replace(prevLine.range, `${header}\n${baseIndent}{`)
                );
                // If auto-closing `}` is on the current line (`    }`), keep body line indented +4 and `}` on next line
                const curTrimmed = curText.trim();
                if (curTrimmed === "}") {
                  edits.push(
                    vscode.TextEdit.replace(curLine.range, `${baseIndent}    \n${baseIndent}}`)
                  );
                } else if (curTrimmed.length === 0) {
                  edits.push(
                    vscode.TextEdit.replace(curLine.range, `${baseIndent}    `)
                  );
                }
                return edits;
              }
            }
          }
          return [];
        }
      },
      "\n",
      "}"
    ),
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
    vscode.languages.registerInlayHintsProvider("noxl", {
      async provideInlayHints(doc, range) {
        const res = await sendRequest("textDocument/inlayHint", {
          textDocument: { uri: doc.uri.toString() },
          range: {
            start: { line: range.start.line, character: range.start.character },
            end: { line: range.end.line, character: range.end.character }
          }
        });
        return (res || []).map((h) => {
          const pos = new vscode.Position(h.position.line, h.position.character);
          const kind = h.kind === 1 ? vscode.InlayHintKind.Type : vscode.InlayHintKind.Parameter;
          const hint = new vscode.InlayHint(pos, h.label, kind);
          hint.paddingLeft = !!h.paddingLeft;
          hint.paddingRight = !!h.paddingRight;
          return hint;
        });
      }
    }),
    vscode.languages.registerCodeActionsProvider(
      "noxl",
      {
        async provideCodeActions(doc, range) {
          flushDocumentChange(doc);
          const res = await sendRequest("textDocument/codeAction", {
            textDocument: { uri: doc.uri.toString() },
            range: {
              start: { line: range.start.line, character: range.start.character },
              end: { line: range.end.line, character: range.end.character }
            }
          });
          return (res || []).map((a) => {
            const action = new vscode.CodeAction(a.title, vscode.CodeActionKind.QuickFix);
            if (a.edit && a.edit.changes) {
              const wsEdit = new vscode.WorkspaceEdit();
              for (const [uriStr, edits] of Object.entries(a.edit.changes)) {
                const uri = vscode.Uri.parse(uriStr);
                for (const e of edits) {
                  const r = new vscode.Range(e.range.start.line, e.range.start.character, e.range.end.line, e.range.end.character);
                  wsEdit.replace(uri, r, e.newText);
                }
              }
              action.edit = wsEdit;
            }
            return action;
          });
        }
      },
      { providedCodeActionKinds: [vscode.CodeActionKind.QuickFix] }
    ),
    // Zero-config F5 debugging: pressing F5 on ANY .noxl file works immediately without a launch.json!
    vscode.debug.registerDebugConfigurationProvider("noxlang", {
      provideDebugConfigurations() {
        return [
          {
            type: "noxlang",
            request: "launch",
            name: "Debug Current .noxl File",
            program: "${file}"
          }
        ];
      },
      resolveDebugConfiguration(folder, config) {
        const editor = vscode.window.activeTextEditor;
        if (!config.type && !config.request && !config.name) {
          if (editor && editor.document.languageId === "noxl") {
            config.type = "noxlang";
            config.name = "Debug Current .noxl File";
            config.request = "launch";
            config.program = editor.document.uri.fsPath;
          }
        }
        if ((!config.program || config.program === "${file}") && editor && editor.document.languageId === "noxl") {
          config.program = editor.document.uri.fsPath;
        }
        if (!config.program) {
          vscode.window.showErrorMessage("Open a .noxl file before starting the NoxLang debugger.");
          return undefined;
        }
        return config;
      }
    }),
    vscode.commands.registerCommand("noxlang.debugCurrentFile", async () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "noxl") {
        vscode.window.showWarningMessage("Open a .noxl file first.");
        return;
      }
      await editor.document.save();
      await vscode.debug.startDebugging(undefined, {
        type: "noxlang",
        request: "launch",
        name: "Debug Current .noxl File",
        program: editor.document.uri.fsPath
      });
    }),
    vscode.commands.registerCommand("noxlang.debugCurrentFileStopOnEntry", async () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "noxl") {
        vscode.window.showWarningMessage("Open a .noxl file first.");
        return;
      }
      await editor.document.save();
      await vscode.debug.startDebugging(undefined, {
        type: "noxlang",
        request: "launch",
        name: "Step Into Current .noxl File",
        program: editor.document.uri.fsPath,
        stopOnEntry: true
      });
    }),
    vscode.commands.registerCommand("noxlang.runCurrentFile", async () => {
      const editor = vscode.window.activeTextEditor;
      if (!editor || editor.document.languageId !== "noxl") {
        vscode.window.showWarningMessage("Open a .noxl file first.");
        return;
      }
      await editor.document.save();
      const exePath = resolveExecutable();
      const filePath = editor.document.uri.fsPath;
      // Run directly via a Pseudoterminal (works with NO workspace folder open AND independent of Git Bash / PowerShell / cmd!)
      const writeEmitter = new vscode.EventEmitter();
      const pty = {
        onDidWrite: writeEmitter.event,
        open: () => {
          writeEmitter.fire(`\x1b[36m> noxlang run "${path.basename(filePath)}"\x1b[0m\r\n`);
          const child = spawn(exePath, ["run", filePath], { cwd: path.dirname(filePath) });
          const emitText = (buf) => writeEmitter.fire(buf.toString("utf8").replace(/\r?\n/g, "\r\n"));
          child.stdout.on("data", emitText);
          child.stderr.on("data", (buf) => writeEmitter.fire(`\x1b[31m${buf.toString("utf8").replace(/\r?\n/g, "\r\n")}\x1b[0m`));
          child.on("error", (err) => {
            writeEmitter.fire(`\x1b[31mFailed to start ${exePath}: ${err.message}\x1b[0m\r\n`);
          });
          child.on("close", (code) => {
            const color = code === 0 ? "32" : "31";
            writeEmitter.fire(`\r\n\x1b[${color}m[Exited with code ${code}]\x1b[0m\r\n`);
          });
        },
        close: () => {}
      };
      const existing = vscode.window.terminals.find((t) => t.name === "NoxLang Run");
      if (existing) existing.dispose();
      const term = vscode.window.createTerminal({ name: "NoxLang Run", pty });
      term.show(true);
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
