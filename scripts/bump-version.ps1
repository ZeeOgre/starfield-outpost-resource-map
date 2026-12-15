<#
.SYNOPSIS
  Sets the plugin version, which is written in one place: the VERSION file at the repository root.
.DESCRIPTION
  VERSION holds one line, a.b.c. Everything else reads it: CMake compiles it into the plugin (src\version.h), .github/scripts/package.sh names the zip from it, and the pull request version check,
  the release workflow and the release notes check read it in GitHub. No other file repeats the number.
  Give the new version with -Version 1.2.0, or let -Bump major|minor|patch count up from the current one. A version that is not higher than the current one is refused (the pull
  request version check would fail on it) unless -Force is given. -Check prints the current version and checks that VERSION is well formed. Use -WhatIf to see what would change.
  After raising the version, write its release note (release-notes\<version>.md): scripts\new-release-notes.ps1 does it with AI.
  Usage:  powershell -ExecutionPolicy Bypass -File scripts\bump-version.ps1 -Version 1.2.0
          powershell -ExecutionPolicy Bypass -File scripts\bump-version.ps1 -Bump minor
          powershell -ExecutionPolicy Bypass -File scripts\bump-version.ps1 -Check
#>
[CmdletBinding(SupportsShouldProcess, DefaultParameterSetName = "Set")]
param(
    [Parameter(ParameterSetName = "Set", Position = 0)][string]$Version,
    [Parameter(ParameterSetName = "Bump")][ValidateSet("major", "minor", "patch")][string]$Bump,
    [Parameter(ParameterSetName = "Check")][switch]$Check,
    [switch]$Force
)
. "$PSScriptRoot\common.ps1"

$path = Join-Path $script:RepoRoot "VERSION"
if (-not (Test-Path $path)) { throw "The VERSION file is missing from the repository root." }
$text = (Get-Content $path -Raw).Trim()
if ($text -notmatch '^\d+\.\d+\.\d+$') { throw "VERSION must hold one version like 1.2.0 (found '$text')." }
$current = [version]$text

if ($Check) {
    Write-Host "VERSION: $current" -ForegroundColor Green
    return
}

if ($Bump) {
    $new = switch ($Bump) {
        "major" { [version]("{0}.0.0" -f ($current.Major + 1)) }
        "minor" { [version]("{0}.{1}.0" -f $current.Major, ($current.Minor + 1)) }
        "patch" { [version]("{0}.{1}.{2}" -f $current.Major, $current.Minor, ($current.Build + 1)) }
    }
} elseif ($Version) {
    if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw "A version is three numbers like 1.2.0 (got '$Version')." }
    $new = [version]$Version
} else {
    throw "Give the new version (-Version 1.2.0) or -Bump major|minor|patch. The current version is $current."
}
# the version is packed into SFSE's version record: major and minor are one byte each, patch twelve bits
if ($new.Major -gt 255 -or $new.Minor -gt 255 -or $new.Build -gt 4095) { throw "Out of range: major and minor go up to 255, patch up to 4095." }
if ($new -le $current -and -not $Force) { throw "$new is not higher than the current $current (the pull request version check would fail). Add -Force to set it anyway." }

Write-Host "Version $current -> $new"
if ($PSCmdlet.ShouldProcess("VERSION", "set the version to $new")) {
    [System.IO.File]::WriteAllText($path, "$new`n", (New-Object System.Text.UTF8Encoding($false)))
}
Write-Host "Done. Now write the release note: powershell -ExecutionPolicy Bypass -File scripts\new-release-notes.ps1 (release-notes\$new.md is required to merge and to release)." -ForegroundColor Green
