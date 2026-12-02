# release-local.ps1 / store-signing-password.ps1 回歸測試。
# 只解析並執行版本遞增與簽章密碼來源的函式，以及兩個參數錯誤路徑；
# 不建置、不打包、不建 tag、不 push、不發布，也不寫入真正的 %LOCALAPPDATA% 憑證檔。
# 執行：pwsh -NoProfile -File scripts/release-local.test.ps1
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$source = Join-Path $PSScriptRoot 'release-local.ps1'
$store = Join-Path $PSScriptRoot 'store-signing-password.ps1'
$originalLocation = Get-Location
$temp = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString())
New-Item -ItemType Directory -Path $temp | Out-Null

function Get-FunctionDefs {
    param([string]$Path, [string[]]$Names)
    $errors = $null
    $tokens = $null
    $ast = [System.Management.Automation.Language.Parser]::ParseFile($Path, [ref]$tokens, [ref]$errors)
    if ($errors) { throw "Parse error in $Path : $($errors[0].Message)" }
    foreach ($name in $Names) {
        $found = @($ast.FindAll({
                    param($node)
                    $node -is [System.Management.Automation.Language.FunctionDefinitionAst] -and
                    $node.Name -eq $name
                }, $false))
        if ($found.Count -ne 1) { throw "Expected exactly one definition of $name in $Path" }
        $found[0].Extent.Text
    }
}

function Assert-False {
    param([bool]$Condition, [string]$Message)
    if ($Condition) { throw $Message }
}

try {
    foreach ($definition in (Get-FunctionDefs -Path $source -Names @('Get-NextReleaseVersion', 'Resolve-SigningPassword'))) {
        . ([scriptblock]::Create($definition))
    }

    # --- 版本遞增：只餵 tag 清單，不碰 repo ---
    $script:tags = @()
    function git { $global:LASTEXITCODE = 0; return $script:tags }

    $script:tags = @('v0.1.67', 'v0.1.66', 'v0.1.65')
    foreach ($case in @(@('patch', '0.1.68'), @('minor', '0.2.0'), @('major', '1.0.0'))) {
        $actual = Get-NextReleaseVersion -Level $case[0]
        if ($actual -ne $case[1]) { throw "Bump $($case[0]) from v0.1.67 gave $actual, expected $($case[1])" }
    }

    # 語意排序：字串排序會把 v0.1.9 排在 v0.1.10 之後。
    $script:tags = @('v0.1.9', 'v0.1.10', 'v0.1.2')
    if ((Get-NextReleaseVersion -Level 'patch') -ne '0.1.11') { throw 'Semantic ordering broken' }
    # 非語意 tag 與非 v* 名稱都要被忽略。
    $script:tags = @('v1.2.3', 'v1.2.3-rc1', 'nightly', 'v2')
    if ((Get-NextReleaseVersion -Level 'minor') -ne '1.3.0') { throw 'Non-semver tags must be ignored' }

    $script:tags = @()
    $caught = ''
    try { Get-NextReleaseVersion -Level 'patch' | Out-Null } catch { $caught = $_.Exception.Message }
    if ($caught -notlike '*No v<major>*') { throw "Missing tag error message changed: $caught" }

    # --- 參數互斥與必填（真的執行腳本，但兩者都在前置檢查前就中止，無副作用）---
    $caught = ''
    try { & $source -Version '0.1.68' -Bump 'patch' } catch { $caught = $_.Exception.Message }
    if ($caught -ne 'Use either -Version or -Bump, not both.') { throw "Combined version args not rejected: $caught" }

    $caught = ''
    try { & $source } catch { $caught = $_.Exception.Message }
    if ($caught -notlike 'Specify the release version:*') { throw "Missing version args not rejected: $caught" }
    Set-Location -LiteralPath $originalLocation

    # --- 密碼來源優先序 ---
    $secret = 'S3cr3t-DoNotPrint-4f8a'
    $credPath = Join-Path $temp 'signing.cred'
    $global:clipboard = ''
    $global:clipReads = 0
    function Get-Clipboard { $global:clipReads++; return $global:clipboard }
    $global:clipWrites = 0
    function Set-Clipboard { param($Value) $global:clipWrites++ }

    Add-Type -AssemblyName System.Security
    $plainBytes = [Text.Encoding]::UTF8.GetBytes($secret)
    $blob = [Security.Cryptography.ProtectedData]::Protect(
        $plainBytes, $null, [Security.Cryptography.DataProtectionScope]::CurrentUser)
    [Array]::Clear($plainBytes, 0, $plainBytes.Length)
    [IO.File]::WriteAllBytes($credPath, $blob)

    # 1) DPAPI 檔存在 → 用它，且完全不碰剪貼簿。
    $env:ROUDAMIX_KEY_PASSWORD = $null
    $global:clipReads = 0
    $output = Resolve-SigningPassword -CredentialPath $credPath *>&1
    $text = @($output | Where-Object { $_ -isnot [string] } | ForEach-Object { "$_" }) -join "`n"
    if (-not ($output -contains $secret)) { throw 'DPAPI store was not used' }
    if ($global:clipReads -ne 0) { throw 'Clipboard must not be read when the DPAPI store exists' }
    if ($text -match [regex]::Escape($secret)) { throw 'Password leaked into output' }

    # 2) 環境變數優先於 DPAPI 檔。
    $env:ROUDAMIX_KEY_PASSWORD = 'env-password-71c'
    if ((Resolve-SigningPassword -CredentialPath $credPath) -ne 'env-password-71c') {
        throw 'ROUDAMIX_KEY_PASSWORD must win over the DPAPI store'
    }
    $env:ROUDAMIX_KEY_PASSWORD = $null

    # 3) -KeyPassword 優先於環境變數與 DPAPI 檔，且不 echo 密碼。
    $env:ROUDAMIX_KEY_PASSWORD = 'env-password-71c'
    $secure = ConvertTo-SecureString -String 'arg-password-2be' -AsPlainText -Force
    $output = Resolve-SigningPassword -KeyPassword $secure -CredentialPath $credPath *>&1
    $text = @($output | Where-Object { $_ -isnot [string] } | ForEach-Object { "$_" }) -join "`n"
    if (-not ($output -contains 'arg-password-2be')) { throw '-KeyPassword must win' }
    if ($text -match 'arg-password-2be') { throw 'Password leaked into output' }
    $env:ROUDAMIX_KEY_PASSWORD = $null

    # 4) 三種來源都沒有 → 剪貼簿後備，且必須警告。
    $global:clipboard = "$secret`r`n"
    $global:clipReads = 0
    $output = Resolve-SigningPassword -CredentialPath (Join-Path $temp 'absent.cred') *>&1
    if (-not ($output -contains $secret)) { throw 'Clipboard fallback must strip trailing newlines' }
    if ($global:clipReads -ne 1) { throw 'Clipboard fallback must read exactly once' }
    if (-not (($output | Where-Object { "$_" -like '*clipboard history*' }))) {
        throw 'Clipboard fallback must warn about clipboard history'
    }

    # 5) 全部落空 → 只報來源，不含任何密碼片段。
    $global:clipboard = ''
    $caught = ''
    try { Resolve-SigningPassword -CredentialPath (Join-Path $temp 'absent.cred') | Out-Null } catch { $caught = $_.Exception.Message }
    foreach ($hint in @('store-signing-password.ps1', 'ROUDAMIX_KEY_PASSWORD', 'clipboard')) {
        if ($caught -notlike "*$hint*") { throw "No-password error must name source '$hint': $caught" }
    }
    if ($caught -match [regex]::Escape($secret)) { throw 'Password leaked into the error message' }

    # --- store-signing-password.ps1 端到端（暫存路徑，不碰 %LOCALAPPDATA%）---
    $storedSecret = 'Owner-Store-Roundtrip-6d1'
    $global:readHostCalls = 0
    function Read-Host {
        param([string]$Prompt, [switch]$AsSecureString)
        $global:readHostCalls++
        ConvertTo-SecureString -String $storedSecret -AsPlainText -Force
    }
    $storePath = Join-Path $temp 'stored/signing.cred'
    $output = & $store -CredentialPath $storePath *>&1
    $text = @($output | Where-Object { $_ -isnot [string] } | ForEach-Object { "$_" }) -join "`n"
    if (-not (Test-Path -LiteralPath $storePath)) { throw 'store script did not create the credential file' }
    if ($text -match [regex]::Escape($storedSecret)) { throw 'store script leaked the password' }
    if ($text -notmatch 'DPAPI-encrypted') { throw 'store script must report DPAPI encryption' }
    $raw = [IO.File]::ReadAllBytes($storePath)
    if ([Text.Encoding]::UTF8.GetString($raw).Contains($storedSecret)) { throw 'credential file holds plaintext' }

    $env:ROUDAMIX_KEY_PASSWORD = $null
    $global:clipReads = 0
    if ((Resolve-SigningPassword -CredentialPath $storePath) -ne $storedSecret) {
        throw 'release-local.ps1 cannot read what store-signing-password.ps1 wrote'
    }
    if ($global:clipReads -ne 0) { throw 'Clipboard read even though the stored credential worked' }

    # 錯誤的檔案位置 → 沒有可用密碼（不是靜默成功）。
    $caught = ''
    try { Resolve-SigningPassword -CredentialPath (Join-Path $temp 'missing.cred') | Out-Null } catch { $caught = $_.Exception.Message }
    if ($caught -notlike '*No signing password*') { throw "Missing password not reported: $caught" }

    $output = & $store -Remove -CredentialPath $storePath *>&1
    if (Test-Path -LiteralPath $storePath) { throw '-Remove did not delete the credential file' }
    if ((@($output | ForEach-Object { "$_" }) -join "`n") -notmatch 'Removed stored signing password') {
        throw '-Remove must report deletion'
    }
    $output = & $store -Remove -CredentialPath $storePath *>&1
    if ((@($output | ForEach-Object { "$_" }) -join "`n") -notmatch 'No stored signing password') {
        throw '-Remove on a missing file must be a no-op report'
    }

    # --- -FromClipboard 備援（剪貼簿用替身，不讀真正的剪貼簿）---
    $clipSecret = 'Owner-Clipboard-Fallback-1a7'
    $clipPath = Join-Path $temp 'clipboard/signing.cred'
    $global:clipboard = "$clipSecret`r`n"
    $global:clipReads = 0
    $global:clipWrites = 0
    $global:readHostCalls = 0
    $output = & $store -FromClipboard -CredentialPath $clipPath *>&1
    $text = @($output | ForEach-Object { "$_" }) -join "`n"
    if (-not (Test-Path -LiteralPath $clipPath)) { throw '-FromClipboard did not create the credential file' }
    if ($global:readHostCalls -ne 0) { throw '-FromClipboard must not prompt interactively' }
    if ($global:clipReads -ne 1) { throw '-FromClipboard must read the clipboard exactly once' }
    if ($global:clipWrites -lt 1) { throw '-FromClipboard must clear the clipboard after reading' }
    if ($text -notmatch 'clipboard history') { throw '-FromClipboard must warn about clipboard history' }
    if ($text -notmatch 'Clear the clipboard now') { throw '-FromClipboard must tell the owner to clear the clipboard' }
    if ($text -match [regex]::Escape($clipSecret)) { throw '-FromClipboard leaked the password' }
    if ([Text.Encoding]::UTF8.GetString([IO.File]::ReadAllBytes($clipPath)).Contains($clipSecret)) {
        throw '-FromClipboard credential file holds plaintext'
    }
    $global:clipReads = 0
    if ((Resolve-SigningPassword -CredentialPath $clipPath) -ne $clipSecret) {
        throw '-FromClipboard value does not round-trip through release-local.ps1'
    }
    if ($global:clipReads -ne 0) { throw 'Clipboard read even though the -FromClipboard credential worked' }

    $global:clipboard = ''
    $caught = ''
    try { & $store -FromClipboard -CredentialPath (Join-Path $temp 'empty/signing.cred') *>&1 | Out-Null } catch { $caught = $_.Exception.Message }
    if ($caught -notlike '*Clipboard holds no password*') { throw "-Empty clipboard not reported: $caught" }
    if (Test-Path -LiteralPath (Join-Path $temp 'empty/signing.cred')) { throw 'Empty clipboard must not write a credential file' }

    Write-Host 'release-local version bump, arg validation, password source chain and DPAPI store checks passed.'
} finally {
    Set-Location -LiteralPath $originalLocation
    Remove-Item -LiteralPath $temp -Recurse -Force -ErrorAction SilentlyContinue
}
