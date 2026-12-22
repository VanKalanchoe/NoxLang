# NoxLang for Visual Studio Code

Syntax highlighting, real-time compiler diagnostics, outline symbols, and autocompletion for **NoxLang (`.noxl`)**, powered directly by `noxlang lsp` with **zero npm dependencies**.

## Install Locally

### One-Click Script (Recommended)
Run the install script from the repository root—it copies the extension **and** automatically configures the path to your built `noxlang` compiler/LSP so it works in any folder:

```powershell
# Windows (or double-click scripts\install_vscode_extension.bat)
.\scripts\install_vscode_extension.bat
```

```bash
# macOS / Linux
./scripts/install_vscode_extension.sh
```

Then reload VS Code (`Ctrl+Shift+P` -> `Developer: Reload Window`) and open any `.noxl` file!

### Option 2 — Extension Development Host
1. Open `editors/vscode` in VS Code.
2. Press `F5`.
3. Open any `.noxl` file (e.g. `examples/combat_sim.noxl` or `examples/modules_and_match.noxl`).

You can still override the executable anytime via `noxlang.executablePath` in VS Code Settings.
