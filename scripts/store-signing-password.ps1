# 一次性設定：把 RoudaMix 更新簽章金鑰密碼以 Windows DPAPI（CurrentUser）加密後存檔，
# 供 scripts/release-local.ps1 自動取用，避免密碼進命令列或剪貼簿。
# 檔案位置：%LOCALAPPDATA%\RoudaMix\signing.cred（只有同一個 Windows 使用者能解開）。
# 用途：
#   設定  pwsh -NoProfile -File scripts/store-signing-password.ps1
#   設定（遮罩輸入被吃掉時的備援，密碼可能被其他程式或 Win+V 歷史讀到）
#         pwsh -NoProfile -File scripts/store-signing-password.ps1 -FromClipboard
#   刪除  pwsh -NoProfile -File scripts/store-signing-password.ps1 -Remove
[CmdletBinding()]
param(
    # 刪除既有 DPAPI 檔（不讀取、不提示密碼）。
    [switch]$Remove,
    # 不互動輸入，改從剪貼簿讀（備援；讀完立即清空剪貼簿）。
    [switch]$FromClipboard,
    # 憑證檔位置；僅供測試覆寫，正常不需指定。
    [string]$CredentialPath = (Join-Path $env:LOCALAPPDATA 'RoudaMix/signing.cred')
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if ($Remove) {
    if (Test-Path -LiteralPath $CredentialPath) {
        Remove-Item -LiteralPath $CredentialPath -Force
        Write-Host "Removed stored signing password: $CredentialPath"
    } else {
        Write-Host "No stored signing password at $CredentialPath"
    }
    exit 0
}

$credDir = Split-Path -Parent $CredentialPath
if (-not (Test-Path -LiteralPath $credDir)) {
    New-Item -ItemType Directory -Path $credDir -Force | Out-Null
}

Add-Type -AssemblyName System.Security
if ($FromClipboard) {
    Write-Warning 'Reading the signing password from the clipboard. Any program, and the Windows clipboard history (Win+V), can read it; clear the clipboard afterwards.'
    $plain = (Get-Clipboard | Out-String) -replace '[\r\n]+$', ''
    # PS 5.1 的 Set-Clipboard 拒絕空字串（ ArgumentNullException ），改放單一空白。
    Set-Clipboard -Value ' '
} else {
    $secure = Read-Host -AsSecureString -Prompt 'RoudaMix updater signing key password'
    $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($secure)
    try { $plain = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr) }
    finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
}
if ([string]::IsNullOrEmpty($plain)) {
    throw $(if ($FromClipboard) { 'Clipboard holds no password; nothing stored.' } else { 'Empty password; nothing stored.' })
}

$bytes = [Text.Encoding]::UTF8.GetBytes($plain)
Remove-Variable plain -ErrorAction SilentlyContinue
try {
    $blob = [Security.Cryptography.ProtectedData]::Protect(
        $bytes, $null, [Security.Cryptography.DataProtectionScope]::CurrentUser)
    # 寫入前驗回解密：這台機器此刻解得開才存，避免留下打不開的 blob。
    $check = [Security.Cryptography.ProtectedData]::Unprotect(
        $blob, $null, [Security.Cryptography.DataProtectionScope]::CurrentUser)
    try {
        if ([Convert]::ToBase64String($check) -cne [Convert]::ToBase64String($bytes)) {
            throw 'DPAPI round-trip verification failed; nothing stored.'
        }
    } finally { [Array]::Clear($check, 0, $check.Length) }
} finally {
    [Array]::Clear($bytes, 0, $bytes.Length)
}

[IO.File]::WriteAllBytes($CredentialPath, $blob)
Write-Host "Stored DPAPI-encrypted signing password at $CredentialPath (CurrentUser scope)"
Write-Host 'scripts/release-local.ps1 will now pick it up automatically.'
if ($FromClipboard) {
    Write-Host 'Clear the clipboard now (Win+V history too); it was read from there and must not stay behind.'
}
