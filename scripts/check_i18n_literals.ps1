# Requires: PowerShell 7. Pure ASCII only (repo rule for scripts/).
#
# Guards the bilingual UI contract: a Chinese literal in product source must sit in
# an explicit language decision, not be hard-coded.
#
# Covered literal forms:
#   1. raw CJK inside a wide string literal
#   2. \uXXXX escapes
#   3. \xXXXX escapes
#
# Acceptance rules (a finding must satisfy one):
#   R1 strong context within the previous 12 lines: IsChinese / StageText /
#      t( / *LiteralTextLocal / *DisplayTextLocal / *Local(
#   R2 zh* language variable on the same line
#   R3 zh* variable plus a ternary nearby (multi-line ternary formatting)
#   R4 explicit EN/ZH pair helper allowlist (RegistrationError)
#   R5 two literals plus a ternary nearby (paired branches)
#   R6 `i18n-ignore` marker on the line (CJK numerals, protocol keywords)
#
# MessageBoxW/MessageBox are deliberately excluded from R4/R5: a Chinese body with
# an English title is not a localized dialog, so those lines only pass on R1/R2/R3.

[CmdletBinding()]
param(
    [string]$Root = '',
    [switch]$ListAll,
    [switch]$SelfTest
)

$ErrorActionPreference = 'Stop'
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)

$rawCjk = [regex]'[\u4e00-\u9fff]'
$escapeCjk = [regex]'\\u[4-9][0-9a-fA-F]{3}|\\x[4-9][0-9a-fA-F]{3}'
$strongContext = 'IsChinese|StageText|LiteralTextLocal|DisplayTextLocal|\bt\('
$zhToken = '\bzh[A-Za-z]*\b'
$pairHelper = 'RegistrationError\(|\bfail\('
# Only a real question mark counts as a branch. A bare ':' would also match "std::"
# and silently accept unrelated hard-coded strings.
$ternary = '\?'
$messageBoxCall = '\bMessageBoxW?\s*\('

$whitelist = @(
    'src/core/Strings.cpp',
    'src/screenshot/ScreenshotToolbarText.cpp',
    'src/screenshot/overlay/OverlayWindowScreenshot.ArrowGeometry.cpp',
    # Protocol keyword matching: Chinese words are data here, not UI copy.
    'src/ocr/document/PaddleCloudDocumentProtocol.cpp',
    'src/ocr/batch/PdfPageRenderer.cpp'
)

function Test-SourceText {
    param(
        [string]$RelativePath,
        [string[]]$Lines
    )

    $offenders = New-Object System.Collections.Generic.List[string]
    $accepted = 0

    for ($i = 0; $i -lt $Lines.Length; $i++) {
        $line = $Lines[$i]
        $trimmed = $line.TrimStart()
        if ($trimmed.StartsWith('//') -or $trimmed.StartsWith('*') -or $trimmed.StartsWith('/*')) { continue }
        if ($line.Contains('i18n-ignore')) { continue }
        if ($line.Contains('OutputDebugString')) { continue }

        # Trailing // comments are documentation, not UI copy.
        $code = ($line -replace '\s//.*$', '')
        if (-not ($rawCjk.IsMatch($code) -or $escapeCjk.IsMatch($code))) { continue }

        $near = $code
        $wide = $code
        for ($back = 1; $back -le 12; $back++) {
            if ($i -lt $back) { break }
            $previous = $Lines[$i - $back]
            $wide = $previous + "`n" + $wide
            if ($back -le 3) { $near = $previous + "`n" + $near }
        }

        $ok = $false
        if ($wide -match $strongContext) { $ok = $true }
        elseif ($code -match $zhToken) { $ok = $true }
        elseif (($near -match $zhToken) -and ($near -match $ternary)) { $ok = $true }

        if (-not $ok -and $code -notmatch $messageBoxCall) {
            $literalCount = ([regex]'L"').Matches($code).Count
            if ($near -match $pairHelper) {
                $ok = $true
            } elseif ($literalCount -ge 2 -and $near -match $ternary) {
                # Paired ternary branches, possibly split across lines.
                $ok = $true
            } elseif ($literalCount -ge 1 -and $near -match '(?m)^\s*\{\s*[A-Za-z_]\w*\s*,') {
                # Explicit EN/ZH table row, possibly wrapped:
                #   { control, L"<zh>",
                #     L"<en>" },
                $ok = $true
            }
        }

        if ($ok) {
            $accepted++
            continue
        }
        $offenders.Add(('{0}:{1}: {2}' -f $RelativePath, ($i + 1), $trimmed))
    }

    return [pscustomobject]@{ Accepted = $accepted; Offenders = $offenders }
}

function Invoke-Guard {
    param([string]$ScanRoot)

    $srcRoot = Join-Path $ScanRoot 'src'
    if (-not (Test-Path $srcRoot)) {
        Write-Host "i18n guard: source root not found: $srcRoot"
        return 2
    }

    $files = Get-ChildItem -Path $srcRoot -Recurse -File -Include *.cpp,*.h |
        Where-Object { $_.FullName -notmatch '\\third_party\\' }

    $offenders = New-Object System.Collections.Generic.List[string]
    $accepted = 0

    foreach ($file in $files) {
        $relative = $file.FullName.Substring($ScanRoot.Length).TrimStart('\', '/').Replace('\', '/')
        if ($whitelist -contains $relative) { continue }
        $lines = [System.IO.File]::ReadAllLines($file.FullName, $utf8NoBom)
        $result = Test-SourceText -RelativePath $relative -Lines $lines
        $accepted += $result.Accepted
        foreach ($item in $result.Offenders) { $offenders.Add($item) }
    }

    if ($ListAll) {
        Write-Host ("i18n guard: {0} localized literal group(s) accepted." -f $accepted)
    }

    if ($offenders.Count -gt 0) {
        Write-Host "i18n guard: hard-coded Chinese literals without a language decision:" -ForegroundColor Red
        foreach ($item in $offenders) { Write-Host ("  " + $item) }
        Write-Host ("FAILED: {0} finding(s)" -f $offenders.Count)
        return 1
    }

    Write-Host ("i18n guard: OK ({0} localized literal group(s) accepted)" -f $accepted)
    return 0
}

function Invoke-SelfTest {
    # Each case must fail or pass exactly as stated; this keeps the guard honest.
    $cases = @(
        @{
            Name = 'message box, u-escape body, English title'
            Body = 'void f(HWND h) { MessageBoxW(h, L"\u4E2D\u6587", L"ZenCrop", MB_OK); }'
            ExpectFail = $true
        },
        @{
            Name = 'message box, x-escape body, English title'
            Body = 'void f(HWND h) { MessageBoxW(h, L"\x4E2D\x6587", L"ZenCrop", MB_OK); }'
            ExpectFail = $true
        },
        @{
            Name = 'plain u-escape without decision'
            Body = 'void f() { const wchar_t *s = L"\u590D\u5236"; (void)s; }'
            ExpectFail = $true
        },
        @{
            Name = 'std:: does not look like a ternary'
            Body = 'void f(HWND h) { std::wstring text = L"\u590D\u5236"; text += std::wstring(L"suffix"); SetWindowTextW(h, text.c_str()); }'
            ExpectFail = $true
        },
        @{
            Name = 'ternary decision'
            Body = 'void f(HWND h) { SetWindowTextW(h, S::IsChinese() ? L"\u4E2D\u6587" : L"Text"); }'
            ExpectFail = $false
        },
        @{
            Name = 'zh variable decision'
            Body = 'void f(HWND h, bool zh) { SetWindowTextW(h, zh ? L"\u4E2D\u6587" : L"Text"); }'
            ExpectFail = $false
        },
        @{
            Name = 'pair helper'
            Body = 'void f() { RegistrationError(L"English", L"\u4E2D\u6587"); }'
            ExpectFail = $false
        },
        @{
            Name = 'i18n-ignore marker'
            Body = 'static const wchar_t kNum[] = L"\u4E00\u4E8C"; // i18n-ignore: data'
            ExpectFail = $false
        }
    )

    $failures = 0
    $index = 0
    foreach ($case in $cases) {
        $index++
        $root = Join-Path $env:TEMP ('zencrop_i18n_selftest_' + [guid]::NewGuid().ToString('N'))
        $src = Join-Path $root 'src'
        New-Item -ItemType Directory -Path $src -Force | Out-Null
        try {
            $file = Join-Path $src 'case.cpp'
            [System.IO.File]::WriteAllText($file, $case.Body + [Environment]::NewLine, $utf8NoBom)
            $exit = Invoke-Guard -ScanRoot $root
            $failed = ($exit -ne 0)
            if ($failed -ne $case.ExpectFail) {
                Write-Host ("SELFTEST FAIL [{0}] {1} (exit={2}, expectedFail={3})" -f
                    $index, $case.Name, $exit, $case.ExpectFail) -ForegroundColor Red
                $failures++
            } else {
                Write-Host ("SELFTEST PASS [{0}] {1}" -f $index, $case.Name)
            }
        } finally {
            [System.IO.Directory]::Delete($root, $true)
        }
    }

    if ($failures -gt 0) {
        Write-Host ("i18n guard self-test FAILED: {0} case(s)" -f $failures)
        return 1
    }
    Write-Host ("i18n guard self-test OK: {0} case(s)" -f $cases.Count)
    return 0
}

if ($SelfTest) {
    exit (Invoke-SelfTest)
}

if ([string]::IsNullOrWhiteSpace($Root)) {
    $Root = Split-Path -Parent $PSScriptRoot
}
exit (Invoke-Guard -ScanRoot $Root)
