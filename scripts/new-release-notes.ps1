<#
.SYNOPSIS
  Writes the release note of the current version with AI and saves it as release-notes\<version>.md.
.DESCRIPTION
  Collects what changed since the last release (commit messages, changed files, which settings and keys are new, and what the previous release already did, so shipped features are
  not announced again), puts it after the instructions in .ai\RELEASE-NOTES.md, and asks Claude
  (the Claude Code command line, `claude -p`) to write the note. The result is checked with .github\scripts\check-release-notes.sh (needs bash: Git for Windows has it) and saved. Read it, edit it by hand if you
  like, and commit it with the version bump: a pull request cannot merge without it, and the release workflows publish it on GitHub and Nexus Mods.
  To change how the AI writes, edit .ai\RELEASE-NOTES.md (the style, what to leave out, examples). -Hint adds one-off advice for this release only.
  -ShowPrompt prints exactly what would be sent and does not call the AI, which is the quickest way to see what the AI is given while tuning.
  Needs the Claude Code CLI (`claude`) installed and signed in.
  Usage:  powershell -ExecutionPolicy Bypass -File scripts\new-release-notes.ps1
          powershell -ExecutionPolicy Bypass -File scripts\new-release-notes.ps1 -Hint "say that frame rate is better when zoomed out" -Force
          powershell -ExecutionPolicy Bypass -File scripts\new-release-notes.ps1 -ShowPrompt
#>
[CmdletBinding()]
param(
    [string]$Version,                # default: the version in the VERSION file
    [string]$Since,                  # a tag or commit to compare with; default: the newest release tag below this version
    [string]$Hint,                   # extra advice for the writer, for this run only
    [string]$Model,                  # passed to `claude --model` (default: the CLI's own default)
    [switch]$Force,                  # replace an existing note
    [switch]$ShowPrompt              # print the prompt and stop
)
$ErrorActionPreference = "Stop"
$repo = Split-Path -Parent $PSScriptRoot
Set-Location $repo
$OutputEncoding = New-Object System.Text.UTF8Encoding($false)
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch {}

# ---- the version being released
if (-not $Version) {
    $Version = (Get-Content VERSION -Raw).Trim()
    if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw "The VERSION file must hold one version like 1.2.0 (found '$Version')" }
}
$notesDir = Join-Path $repo "release-notes"
$out = Join-Path $notesDir "$Version.md"
if ((Test-Path $out) -and -not $Force -and -not $ShowPrompt) { throw "release-notes\$Version.md already exists. Edit it, or run again with -Force to write it anew." }

# ---- what to compare with: the newest release tag whose version is lower than this one
if (-not $Since) {
    $current = [version]$Version
    foreach ($tag in (& git tag --list "v*" --sort=-v:refname)) {
        $mt = [regex]::Match($tag, '^v(\d+\.\d+\.\d+)')
        if ($mt.Success -and [version]$mt.Groups[1].Value -lt $current) { $Since = $tag; break }
    }
}
if (-not $Since) { $Since = (& git rev-list --max-parents=0 HEAD | Select-Object -Last 1) }
Write-Host "Writing the note for $Version from the changes since $Since ..."

function Limit([string]$Text, [int]$Max) { if ($Text.Length -le $Max) { $Text } else { $Text.Substring(0, $Max) + "`n[... cut: $($Text.Length - $Max) more characters ...]" } }

$log = (& git log --no-merges --date=short "--pretty=format:%h %ad %s%n%b%n--" "$Since..HEAD") -join "`n"
$files = (& git diff --stat "$Since..HEAD" -- . ":(exclude)build*" ":(exclude)dist" ":(exclude)*.md" ":(exclude)release-notes") -join "`n"
# Which setting and key names are new? A name is "existing" when the previous release already mentions it, as a whole word, anywhere in its source or docs. (A diff of the reference
# ini files would show a whole file as new when it did not exist yet in the previous release, and the AI would announce every old key as an addition.)
$keys = @()
foreach ($f in "release/settings.ini", "release/controls.ini") {
    $t = (& git show "HEAD:$f" 2>$null) -join "`n"
    foreach ($m in [regex]::Matches($t, '(?m)^\s*;?\s*([A-Za-z_][A-Za-z0-9_]*)\s*=')) { $keys += $m.Groups[1].Value }
}
$newKeys = @(); $oldKeys = @()
foreach ($k in ($keys | Select-Object -Unique)) {
    & git grep -q -w -F -e $k $Since -- src release README.md 2>$null   # the name as a whole word
    if ($LASTEXITCODE -eq 0) { $oldKeys += $k } else { $newKeys += $k }
}

# what the previous release already did (its Nexus page feature list and default keys): changes to these are fixes or changes, never additions
$before = ""
$page = (& git show "$($Since):release/nexus-page.md" 2>$null) -join "`n"
$fm = [regex]::Match($page, '(?s)\[size=4\]\[b\]Main features.*?(?=\[size=4\]\[b\]Requirements)')
if ($fm.Success) { $before = $fm.Value } else { $before = ((& git show "$($Since):README.md" 2>$null) | Select-Object -First 60) -join "`n" }
# the final defaults: the reference files as they are now (an early commit can say a default is X and a later one change it to Y)
$current = ""
foreach ($f in "release/settings.ini", "release/controls.ini") { $current += "--- $f`n" + ((& git show "HEAD:$f" 2>$null) -join "`n") + "`n" }
# the maintainers' own docs show what they consider new: the changes to the player-facing texts
$docs = (& git diff "$Since..HEAD" -- release/README.txt release/nexus-page.md) -join "`n"
if (-not $log.Trim()) { throw "There are no commits since ${Since}: nothing to write a note about." }

# the previous note is the best example of the style that was published
$example = ""
$previous = Get-ChildItem $notesDir -Filter "*.md" -ErrorAction SilentlyContinue | Where-Object { $_.BaseName -ne $Version -and $_.BaseName -match '^\d+\.\d+\.\d+$' } |
    Sort-Object { [version]$_.BaseName } -Descending | Select-Object -First 1
if ($previous) { $example = "## The previous release note ($($previous.BaseName)), for the style only`n" + (Get-Content $previous.FullName -Raw) }

$instructions = Get-Content ".ai\RELEASE-NOTES.md" -Raw
$prompt = @"
$instructions

------------------------------------------------------------
# Your task
Write the release note for version $Version of Outpost Resource Map. The previous release is $Since. Follow the instructions above exactly and reply with the file contents only.
$(if ($Hint) { "`nAdvice for this release from the maintainer: $Hint`n" })
$example

## Commits since $Since (newest first; the messages say what each change did)
$(Limit $log 30000)

## Files changed (summary)
$(Limit $files 4000)

## What the previous release ($Since) already did - NOT new, whatever the commits say
$(Limit $before 4000)

## Settings and key names
New since $($Since): $(if ($newKeys) { $newKeys -join ', ' } else { '(none)' })
Already in $($Since) (never describe these as added): $(if ($oldKeys) { $oldKeys -join ', ' } else { '(none)' })

## The reference settings as they are NOW (the defaults and values here are final; trust them over any commit subject)
$(Limit $current 6000)

## Changes to the player-facing texts (release README and Nexus page)
$(if ($docs) { Limit $docs 5000 } else { '(none)' })
"@

if ($ShowPrompt) { $prompt; return }

$claude = Get-Command claude -ErrorAction SilentlyContinue
if (-not $claude) { throw "The Claude Code CLI (claude) was not found. Install it from https://claude.com/claude-code and sign in, or write release-notes\$Version.md by hand (the format is in .ai\RELEASE-NOTES.md)." }

$arguments = @("-p", "--output-format", "text")
if ($Model) { $arguments += @("--model", $Model) }
Write-Host "Asking Claude ($($claude.Source)) ..."
$reply = ($prompt | & $claude.Source @arguments) -join "`n"
if ($LASTEXITCODE) { throw "claude exited with code $LASTEXITCODE" }

# the reply should be the file itself; remove a code fence or chatter in front if the model added one
$reply = $reply.Trim()
$reply = [regex]::Replace($reply, '(?s)\A```[a-z]*\r?\n(.*?)\r?\n```\z', '$1')
$start = $reply.IndexOf("---")
if ($start -gt 0) { $reply = $reply.Substring($start) }

New-Item -ItemType Directory -Force $notesDir | Out-Null
[System.IO.File]::WriteAllText($out, $reply.Trim() + "`n", (New-Object System.Text.UTF8Encoding($false)))
Write-Host "Saved release-notes\$Version.md. Checking it ..."
# the same check the pull request runs; Git for Windows brings bash (use its own, not the WSL launcher in System32)
$bash = $null
$gitCmd = Get-Command git -ErrorAction SilentlyContinue
if ($gitCmd) { $candidate = Join-Path (Split-Path (Split-Path $gitCmd.Source -Parent) -Parent) "bin\bash.exe"; if (Test-Path $candidate) { $bash = $candidate } }
if (-not $bash) { $found = Get-Command bash -ErrorAction SilentlyContinue; if ($found -and $found.Source -notlike "*\System32\*") { $bash = $found.Source } }
if (-not $bash) { throw "bash was not found (it comes with Git for Windows). Run .github/scripts/check-release-notes.sh --version $Version yourself." }
& $bash ".github/scripts/check-release-notes.sh" --version $Version
if ($LASTEXITCODE) { Write-Host "The note was saved but does not pass the check. Edit it, or run again with -Force (and -Hint to steer it)." -ForegroundColor Yellow; exit 1 }
Write-Host ""
Get-Content $out
Write-Host "`nRead it, edit what you want, and commit release-notes\$Version.md with the version bump." -ForegroundColor Green
