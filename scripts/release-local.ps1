# 暫時性本地發布腳本：帳號 Actions 額度鎖定期間，以本機取代 release.yml 的 build+publish。
# 步驟與 CI 完全對齊：版本/衝突驗證 -> 建置+完整測試+打包 -> SHA256/資產檢查 -> 建 tag -> 推送 -> GitHub Release。
# 恢復 CI 發布：把 release.yml 的 push: tags: ['v*'] 觸發加回即可。
# 前置：gh 已登入、rust 1.97.1、7z、ffmpeg、~/.tauri/roudamix.key。
# 版本：-Bump patch|minor|major 從最新 v* tag 推出下一個版本；或用 -Version 指定（兩者不可併用）。
# 密碼來源（依序）：-KeyPassword、環境變數 ROUDAMIX_KEY_PASSWORD、DPAPI 加密檔
# （%LOCALAPPDATA%\RoudaMix\signing.cred，用 scripts/store-signing-password.ps1 設定），
# 最後才退回剪貼簿（會警告：任何程式與 Win+V 剪貼簿歷史都讀得到）。
[CmdletBinding()]
param(
    # 明確指定版本（例如 0.1.68）。與 -Bump 不可併用。
    [string]$Version,
    # 從最新 v* tag 自動遞增版本號。
    [ValidateSet('patch', 'minor', 'major')][string]$Bump,
    # 簽章金鑰密碼。相容保留；命令列參數會出現在行程清單，不建議，優先用 DPAPI store。
    [securestring]$KeyPassword,
    # 簽章密碼 DPAPI 檔位置；僅供測試覆寫，正常不需指定。
    [string]$CredentialPath = (Join-Path $env:LOCALAPPDATA 'RoudaMix/signing.cred'),
    # 保留為 GitHub 草稿 release，先檢查下載檔案再手動公開。
    [switch]$Draft,
    # 緊急時略過完整測試（不建議；正式發布應保留測試門檻）。
    [switch]$SkipTests,
    # 只跑前置檢查與版本／衝突驗證，不建置、不發布。
    [switch]$ValidateOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
# 本機 PS 5.1 的 Microsoft.PowerShell.Utility 損壞（缺 Get-FileHash），必須用 pwsh 7 執行本腳本。
if ($PSVersionTable.PSVersion.Major -lt 7) { throw 'Run this script with pwsh (PowerShell 7): pwsh -NoProfile -File scripts/release-local.ps1 ...' }
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
Set-Location -LiteralPath $repoRoot

if ($Version -and $Bump) { throw 'Use either -Version or -Bump, not both.' }
if (-not $Version -and -not $Bump) {
    throw 'Specify the release version: -Bump patch|minor|major (next version from the latest v* tag), or -Version <x.y.z>.'
}

# 從最新語意版本 tag（v*）推出下一個版本；版本寫入哪些檔案仍由 release.py prepare 決定。
function Get-NextReleaseVersion {
    param([Parameter(Mandatory = $true)][string]$Level)
    $raw = @(git tag --list 'v*')
    if ($LASTEXITCODE -ne 0) { throw 'git tag failed' }
    $versions = @($raw | ForEach-Object {
            if ($_ -match '^v(\d+)\.(\d+)\.(\d+)$') {
                [version]('{0}.{1}.{2}' -f $Matches[1], $Matches[2], $Matches[3])
            }
        })
    if ($versions.Count -eq 0) { throw 'No v<major>.<minor>.<patch> tags found; pass -Version explicitly.' }
    $latest = $versions | Sort-Object | Select-Object -Last 1
    switch ($Level) {
        'patch' { return '{0}.{1}.{2}' -f $latest.Major, $latest.Minor, ($latest.Build + 1) }
        'minor' { return '{0}.{1}.0' -f $latest.Major, ($latest.Minor + 1) }
        'major' { return '{0}.0.0' -f ($latest.Major + 1) }
    }
}

# 簽章密碼來源鏈：-KeyPassword > ROUDAMIX_KEY_PASSWORD > DPAPI store > 剪貼簿。
# 明文只在呼叫端存進 bundler 用的 env；任何分支都不得印出密碼。
function Resolve-SigningPassword {
    param(
        [securestring]$KeyPassword,
        [string]$CredentialPath
    )
    if ($KeyPassword) {
        Write-Warning '-KeyPassword is visible in the process command line; prefer scripts/store-signing-password.ps1 (DPAPI store).'
        $bstr = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($KeyPassword)
        try { $plain = [Runtime.InteropServices.Marshal]::PtrToStringBSTR($bstr) }
        finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($bstr) }
        if (-not [string]::IsNullOrEmpty($plain)) { return $plain }
    }
    if (-not [string]::IsNullOrEmpty($env:ROUDAMIX_KEY_PASSWORD)) {
        Write-Host 'Using signing password from ROUDAMIX_KEY_PASSWORD.'
        return $env:ROUDAMIX_KEY_PASSWORD
    }
    if (Test-Path -LiteralPath $CredentialPath) {
        Add-Type -AssemblyName System.Security
        $bytes = [Security.Cryptography.ProtectedData]::Unprotect(
            [IO.File]::ReadAllBytes($CredentialPath), $null,
            [Security.Cryptography.DataProtectionScope]::CurrentUser)
        try { $plain = [Text.Encoding]::UTF8.GetString($bytes) }
        finally { [Array]::Clear($bytes, 0, $bytes.Length) }
        if (-not [string]::IsNullOrEmpty($plain)) {
            Write-Host "Using signing password from DPAPI store: $CredentialPath"
            return $plain
        }
    }
    Write-Warning 'Reading the signing password from the clipboard. Any program, and the Windows clipboard history (Win+V), can read it; clear the clipboard afterwards. Prefer scripts/store-signing-password.ps1.'
    # 本機主控台會吃掉遮罩輸入（實測：masked length=0, plain=3），只剩剪貼簿這條後備；
    # 僅去除結尾換行（複製時常見），不動其他字元。讀完立即清空剪貼簿減少殘留。
    $clip = (Get-Clipboard | Out-String) -replace '[\r\n]+$', ''
    # PS 5.1 的 Set-Clipboard 拒絕空字串（ ArgumentNullException ），改放單一空白。
    Set-Clipboard -Value ' '
    if ([string]::IsNullOrEmpty($clip)) {
        throw 'No signing password available. Run: pwsh -NoProfile -File scripts/store-signing-password.ps1, or set ROUDAMIX_KEY_PASSWORD, or copy the password to the clipboard.'
    }
    return $clip
}

function Invoke-ReleaseCommand {
    param([string]$Command, [string[]]$Arguments)
    $timer = [Diagnostics.Stopwatch]::StartNew()
    try {
        & $Command @Arguments
        if ($LASTEXITCODE -ne 0) { throw "Command failed ($LASTEXITCODE): $Command" }
    } finally {
        Write-Host ("[release timing] {0} {1}: {2:N1}s" -f $Command, $Arguments[0], $timer.Elapsed.TotalSeconds)
    }
}

function Assert-Tool {
    param([string]$Name)
    if (-not (Get-Command $Name -ErrorAction SilentlyContinue)) {
        throw "Missing required tool: $Name"
    }
}

# 探測指令（預期可能失敗）：暫時降回 Continue，stderr 不會在 EAP=Stop 下被提升為終止錯誤。
function Test-CommandResult {
    param([scriptblock]$Probe)
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        & $Probe
        return ($LASTEXITCODE -eq 0)
    } finally {
        $ErrorActionPreference = $previous
    }
}

# --- 前置檢查 ---
foreach ($tool in @('git', 'gh', 'node', 'npm', 'cmake', 'python', 'cargo', '7z')) { Assert-Tool $tool }
if (-not $SkipTests) { Assert-Tool 'ffmpeg' }

if ($Bump) {
    $Version = Get-NextReleaseVersion -Level $Bump
    Write-Host "Bump $Bump from the latest v* tag: $Version"
}

# 本機 engine/build 若以不同產生器平台配置過（例如預設 Win32），與 CI 同步的 -A x64 不符，
# cmake 會拒絕重新配置。偵測到不符時移除過期快取（純建置產物，可安全重建）。
$cache = Join-Path $repoRoot 'engine/build/CMakeCache.txt'
if (Test-Path -LiteralPath $cache) {
    $cachedPlatform = ((Get-Content $cache | Where-Object { $_ -like 'CMAKE_GENERATOR_PLATFORM:*' }) -replace '^CMAKE_GENERATOR_PLATFORM:INTERNAL=', '')
    if ($cachedPlatform -ne 'x64') {
        $shown = if ($cachedPlatform) { $cachedPlatform } else { '<default Win32>' }
        if ($ValidateOnly) {
            Write-Warning "engine/build was configured for platform '$shown', not x64; it will be removed and reconfigured during release."
        } else {
            Write-Host "Removing stale engine/build (platform '$shown'); reconfiguring for x64 during build..."
            Remove-Item -LiteralPath (Join-Path $repoRoot 'engine/build') -Recurse -Force
        }
    }
}

# build-release.ps1 拒收既存的 output/release 與 target/release-* staging（避免混入舊版資產；
# CI 永遠是乾淨 checkout）。本地重跑時移除上次失敗或舊版殘留：資產全量重建，已發布版本仍存於 GitHub。
$stalePaths = @('output/release', 'target/release-source', 'target/release-portable',
    'target/release-installer-check') | ForEach-Object { Join-Path $repoRoot $_ }
foreach ($stalePath in $stalePaths) {
    if (-not (Test-Path -LiteralPath $stalePath)) { continue }
    if ($ValidateOnly) {
        Write-Warning "$stalePath already exists; it will be removed before building."
    } else {
        Write-Host "Removing stale $stalePath..."
        Remove-Item -LiteralPath $stalePath -Recurse -Force
    }
}

# 只要求 tracked 檔案乾淨；untracked 的本機工具目錄不影響 release.py 的來源打包（僅收 tracked 檔）。
$dirty = git status --porcelain --untracked-files=no
if ($dirty) { throw "Working tree has uncommitted tracked changes; commit or stash first:`n$dirty" }

if (-not (Test-CommandResult { gh auth status > $null 2>&1 })) {
    throw 'gh CLI is not authenticated; run: gh auth login'
}

$rustcVersion = (& rustc --version) -replace '^rustc ', ''
if ($rustcVersion -notlike '1.97.1*') {
    Write-Warning "Local rustc is $rustcVersion; CI pins 1.97.1. Build proceeds with the local toolchain."
}

# 程式內自動更新簽章金鑰（加密格式，需要密碼）。
$keyPath = Join-Path $env:USERPROFILE '.tauri/roudamix.key'
if ($env:TAURI_SIGNING_PRIVATE_KEY) {
    Write-Host 'Using TAURI_SIGNING_PRIVATE_KEY from environment.'
} elseif ((Test-Path -LiteralPath $keyPath) -and (Test-Path -LiteralPath "$keyPath.pub")) {
    $confPub = (Get-Content src-tauri/tauri.conf.json -Raw | ConvertFrom-Json).plugins.updater.pubkey
    $filePub = (Get-Content "$keyPath.pub" -Raw).Trim()
    if ($filePub -ne $confPub) { throw "Updater pubkey mismatch between $keyPath.pub and src-tauri/tauri.conf.json" }
    Write-Host "Using signing key: $keyPath"
} else {
    throw "Missing updater signing key: set TAURI_SIGNING_PRIVATE_KEY or provide $keyPath (+ .pub)"
}

# --- 版本與衝突驗證（對齊 CI 的 Validate release version and target）---
Invoke-ReleaseCommand python @('scripts/release.py', 'prepare', '--version', $Version)
$meta = Get-Content target/release-meta/build.json -Raw | ConvertFrom-Json
$tag = $meta.tag
$repo = gh repo view --json nameWithOwner -q .nameWithOwner
if ($LASTEXITCODE -ne 0) { throw 'Cannot resolve GitHub repository' }
# gh release view returns non-zero for a missing release; drafts visible to collaborators.
# 直接呼叫（不用 & scriptblock 包裹）：本機 PowerShell 對「scriptblock 内帶變數參數呼叫原
# 生指令」會把該參數換成 -encodedCommand <原始碼>，導致檢查被靜默繞過（已實測重現）。
$previousEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
gh release view $tag --repo $repo > $null 2>&1
$releaseExists = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = $previousEap
if ($releaseExists) {
    throw "Release $tag already exists; choose a new version or delete the old release."
}
$tagCommit = $null
$previousEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
git rev-parse --verify "refs/tags/$tag^{commit}" > $null 2>&1
if ($LASTEXITCODE -eq 0) {
    $tagCommit = git rev-parse --verify "refs/tags/$tag^{commit}"
}
$ErrorActionPreference = $previousEap
if ($tagCommit -and $tagCommit -ne $meta.commit) { throw "Existing tag $tag points to a different commit" }
$remoteTags = git ls-remote --tags origin "refs/tags/$tag"
if ($remoteTags -and -not ($remoteTags -match [regex]::Escape($meta.commit))) {
    throw "Remote tag $tag points to a different commit"
}

if ($ValidateOnly) {
    Write-Host "Preflight OK: $tag @ $($meta.commit)"
    exit 0
}

# --- 建置 + 完整測試 + 打包（= CI build job 的 Test, build portable... 步驟）---
$env:TAURI_SIGNING_PRIVATE_KEY = Get-Content -LiteralPath $keyPath -Raw
$plainKeyPassword = Resolve-SigningPassword -KeyPassword $KeyPassword -CredentialPath $CredentialPath
$env:TAURI_SIGNING_PRIVATE_KEY_PASSWORD = $plainKeyPassword
Remove-Variable plainKeyPassword -ErrorAction SilentlyContinue
# Fail fast on a wrong key password: probe-sign a temp file via the same env vars the
# bundler uses, instead of discovering the wrong password minutes into the build.
# stdin=NUL so tauri can never fall back to an interactive prompt here; stdout to NUL
# keeps the boolean clean, stderr stays visible for diagnosis.
$probe = Join-Path ([IO.Path]::GetTempPath()) 'roudamix-sign-probe.txt'
Set-Content -LiteralPath $probe -Value 'signing probe' -Encoding ascii
$previousEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
cmd /c "npm.cmd run tauri -- signer sign `"$probe`" < NUL > NUL"
$signOk = ($LASTEXITCODE -eq 0)
$ErrorActionPreference = $previousEap
Remove-Item -LiteralPath $probe, "$probe.sig" -Force -ErrorAction SilentlyContinue
if (-not $signOk) {
    throw 'Updater signing probe failed (error above); wrong -KeyPassword for the key generated 2026-09-16?'
}
# build-release.ps1 以 pwsh 執行（與 CI 的 shell: pwsh 一致）；本機 Windows PowerShell 5.1 的
# Microsoft.PowerShell.Utility 模組損壞（缺 Get-FileHash），不可作為後備。
$psExe = if (Get-Command pwsh -ErrorAction SilentlyContinue) { 'pwsh' } else { throw 'pwsh (PowerShell 7) is required' }
$buildArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', 'scripts/build-release.ps1', '-Version', $Version)
if ($SkipTests) { $buildArgs += '-SkipTests' }
Invoke-ReleaseCommand $psExe $buildArgs

# --- 資產完整性（= CI publish job 的 sha256sum --check 與必備檔案檢查）---
$assetRoot = Join-Path $repoRoot 'output/release'
foreach ($line in Get-Content (Join-Path $assetRoot 'SHA256SUMS.txt')) {
    if (-not $line.Trim()) { continue }
    $parts = $line -split '  ', 2
    $actual = (Get-FileHash -LiteralPath (Join-Path $assetRoot $parts[1]) -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actual -ne $parts[0].ToLowerInvariant()) { throw "SHA256 mismatch: $($parts[1])" }
}
foreach ($suffix in @('windows-x64-portable.zip', 'windows-x64-setup.exe', 'source.tar.gz', 'latest.json', 'windows-x64-setup.exe.sig')) {
    $name = if ($suffix -eq 'latest.json') { $suffix } else { "RoudaMix-$Version-$suffix" }
    if (-not (Test-Path -LiteralPath (Join-Path $assetRoot $name))) { throw "Missing release asset: $name" }
}

# --- 建 tag、推送、發布（= CI publish job；release.py prepare 記錄的 HEAD 即發布提交）---
$previousEap = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
git rev-parse --verify "refs/tags/$tag" > $null 2>&1
$tagMissing = ($LASTEXITCODE -ne 0)
$ErrorActionPreference = $previousEap
if ($tagMissing) {
    git tag -a $tag -m "RoudaMix $Version" $meta.commit
    if ($LASTEXITCODE -ne 0) { throw "git tag $tag failed" }
}
git push origin HEAD
if ($LASTEXITCODE -ne 0) { throw 'git push (branch) failed' }
git push origin "refs/tags/$tag"
if ($LASTEXITCODE -ne 0) { throw "git push (tag $tag) failed" }

$createArgs = @('release', 'create', $tag, '--draft', '--target', $meta.commit,
    '--title', "RoudaMix $Version", '--notes-file', 'target/release-meta/notes.md')
if ($Version -match '-') { $createArgs += '--prerelease' }
$createArgs += (Get-ChildItem -LiteralPath $assetRoot -File | ForEach-Object { $_.FullName })
Invoke-ReleaseCommand gh $createArgs

if ($Draft) {
    Write-Host "Draft created. After inspection, publish with: gh release edit $tag --draft=false"
} else {
    gh release edit $tag --draft=false
    if ($LASTEXITCODE -ne 0) { throw 'Failed to publish (un-draft) the release' }
    Write-Host "Release published: https://github.com/$repo/releases/tag/$tag"
}
