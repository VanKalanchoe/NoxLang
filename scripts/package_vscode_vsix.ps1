param(
    [Parameter(Mandatory = $true)]
    [string]$RootDir,
    [Parameter(Mandatory = $true)]
    [string]$OutputVsix,
    [Parameter(Mandatory = $true)]
    [string]$NoxlangExe
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$extSrc = Join-Path $RootDir "editors\vscode"
$outDir = Split-Path -Parent $OutputVsix
if (-not (Test-Path $outDir)) {
    New-Item -ItemType Directory -Path $outDir -Force | Out-Null
}
if (Test-Path $OutputVsix) {
    Remove-Item -Force $OutputVsix
}

$contentTypesXml = @'
<?xml version="1.0" encoding="utf-8"?>
<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
  <Default Extension=".json" ContentType="application/json"/>
  <Default Extension=".js" ContentType="application/javascript"/>
  <Default Extension=".md" ContentType="text/markdown"/>
  <Default Extension=".txt" ContentType="text/plain"/>
  <Default Extension=".vsixmanifest" ContentType="text/xml"/>
</Types>
'@

$manifestXml = @'
<?xml version="1.0" encoding="utf-8"?>
<PackageManifest Version="2.0.0" xmlns="http://schemas.microsoft.com/developer/vsx-schema/2011" xmlns:d="http://schemas.microsoft.com/developer/vsx-schema-design/2011">
  <Metadata>
    <Identity Language="en-US" Id="noxlang" Version="0.2.0" Publisher="noxiouse"/>
    <DisplayName>NoxLang</DisplayName>
    <Description xml:space="preserve">Syntax highlighting, live diagnostics, completions, Go to Definition (LSP), and step-debugging (DAP) for NoxLang (.noxl).</Description>
    <Categories>Programming Languages</Categories>
  </Metadata>
  <Installation>
    <InstallationTarget Id="Microsoft.VisualStudio.Code"/>
  </Installation>
  <Dependencies/>
  <Assets>
    <Asset Type="Microsoft.VisualStudio.Code.Manifest" Path="extension/package.json" Addressable="true"/>
  </Assets>
</PackageManifest>
'@

function Add-TextEntry {
    param($Archive, [string]$EntryName, [string]$Text)
    $entry = $Archive.CreateEntry($EntryName, [System.IO.Compression.CompressionLevel]::Optimal)
    $writer = New-Object System.IO.StreamWriter($entry.Open(), [System.Text.UTF8Encoding]::new($false))
    try {
        $writer.Write($Text)
    } finally {
        $writer.Dispose()
    }
}

$zip = [System.IO.Compression.ZipFile]::Open($OutputVsix, [System.IO.Compression.ZipArchiveMode]::Create)
try {
    Add-TextEntry -Archive $zip -EntryName "[Content_Types].xml" -Text $contentTypesXml
    Add-TextEntry -Archive $zip -EntryName "extension.vsixmanifest" -Text $manifestXml
    Add-TextEntry -Archive $zip -EntryName "extension/noxlang_path.txt" -Text $NoxlangExe

    $srcFull = (Resolve-Path $extSrc).Path
    Get-ChildItem -Path $srcFull -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring($srcFull.Length + 1).Replace('\', '/')
        $entryName = "extension/$rel"
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
            $zip, $_.FullName, $entryName, [System.IO.Compression.CompressionLevel]::Optimal
        ) | Out-Null
    }
} finally {
    $zip.Dispose()
}

Write-Output "Packaged VSIX: $OutputVsix"
