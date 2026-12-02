<#
.SYNOPSIS
Runs clang-tidy on the project's sources, in parallel, optionally only on what changed since a base.

.DESCRIPTION
With -Base, checks the .cpp files changed since the merge base with that ref (committed, staged, unstaged
or untracked), plus every .cpp file that includes a changed header, directly or through other headers.
A change to the clang-tidy or CMake configuration, the CI workflow or this script checks everything. Without -Base,
checks every source file.

Exits 1 if clang-tidy reports anything in any file.

.EXAMPLE
./tools/Invoke-ClangTidy.ps1 -Build build-clang -Base origin/main
#>
param(
    # A build directory configured with clang-cl, holding compile_commands.json.
    [string]$Build = 'build-clang',
    # A git ref to diff against; empty checks every file.
    [string]$Base = '',
    [string]$ClangTidy = 'clang-tidy',
    [int]$Jobs = [Environment]::ProcessorCount
)

$ErrorActionPreference = 'Stop'
Set-Location (Split-Path $PSScriptRoot -Parent)

function Get-Sources([string[]]$Patterns)
{
    @(git ls-files -- $Patterns) + @(git ls-files --others --exclude-standard -- $Patterns) |
        Where-Object { $_ } | Sort-Object -Unique
}

$allSources = @(Get-Sources 'src/*.cpp', 'tests/*.cpp')
$files = $allSources
$scope = 'all files'

if ($Base)
{
    $mergeBase = git merge-base $Base HEAD 2>$null
    if ($LASTEXITCODE -ne 0 -or -not $mergeBase)
    {
        Write-Warning "No merge base with $Base; checking every file."
    }
    else
    {
        $changed = @(git diff --name-only $mergeBase) + @(git ls-files --others --exclude-standard) |
            Where-Object { $_ } | ForEach-Object { $_ -replace '\\', '/' } | Sort-Object -Unique
        $everything = $changed | Where-Object {
            $_ -match '(^|/)(\.clang-tidy|CMakeLists\.txt)$' -or $_ -match '\.cmake$' -or
            $_ -in 'tools/Invoke-ClangTidy.ps1', '.github/workflows/ci.yml'
        }
        if ($everything)
        {
            $scope = "all files ($(@($everything)[0]) changed)"
        }
        else
        {
            # Headers that changed, then every header including one of them, until nothing new is added.
            $includes = @{}
            foreach ($file in Get-Sources 'src/*.h', 'tests/*.h', 'src/*.cpp', 'tests/*.cpp')
            {
                $includes[$file] = @([regex]::Matches((Get-Content -Raw $file), '#include\s+"([^"]+)"') |
                                     ForEach-Object { Split-Path $_.Groups[1].Value -Leaf })
            }
            $headers = @{}
            $changed | Where-Object { $_ -match '^(src|tests)/.*\.h$' } |
                ForEach-Object { $headers[(Split-Path $_ -Leaf)] = $true }
            do
            {
                $added = $false
                foreach ($file in $includes.Keys | Where-Object { $_ -like '*.h' })
                {
                    $leaf = Split-Path $file -Leaf
                    if (-not $headers.ContainsKey($leaf) -and ($includes[$file] | Where-Object { $headers.ContainsKey($_) }))
                    {
                        $headers[$leaf] = $true
                        $added = $true
                    }
                }
            } while ($added)

            $files = @($allSources | Where-Object {
                ($changed -contains $_) -or ($includes[$_] | Where-Object { $headers.ContainsKey($_) })
            })
            $scope = "changed since $Base"
        }
    }
}

"clang-tidy: $($files.Count) of $($allSources.Count) files ($scope), $Jobs at a time"
if ($files.Count -eq 0)
{
    exit 0
}

$tidy = (Get-Command $ClangTidy).Source
$temp = Join-Path ([IO.Path]::GetTempPath()) "openera-tidy-$PID"
New-Item -ItemType Directory -Force $temp | Out-Null
$running = New-Object System.Collections.Generic.List[object]
$failed = New-Object System.Collections.Generic.List[string]
$github = [bool]$env:GITHUB_ACTIONS

function Complete-Run($run)
{
    $run.Process.WaitForExit()
    if ($run.Process.ExitCode -ne 0)
    {
        $failed.Add($run.File)
        $output = @(Get-Content $run.Out) + @(Get-Content $run.Err) | Where-Object { $_ }
        if ($github) { "::group::$($run.File) failed" } else { "FAILED $($run.File)" }
        $output
        if ($github) { '::endgroup::' }
    }
}

$index = 0
foreach ($file in $files)
{
    while ($running.Count -ge $Jobs)
    {
        $done = $running | Where-Object { $_.Process.HasExited } | Select-Object -First 1
        if (-not $done)
        {
            Start-Sleep -Milliseconds 100
            continue
        }
        Complete-Run $done
        [void]$running.Remove($done)
    }
    $index++
    $out = Join-Path $temp "$index.out"
    $err = Join-Path $temp "$index.err"
    $process = Start-Process -FilePath $tidy -ArgumentList '-p', $Build, '--quiet', $file -NoNewWindow -PassThru `
        -RedirectStandardOutput $out -RedirectStandardError $err
    $null = $process.Handle # Windows PowerShell only reports ExitCode for a process whose handle it opened.
    $running.Add([pscustomobject]@{ File = $file; Process = $process; Out = $out; Err = $err })
}
foreach ($run in $running)
{
    Complete-Run $run
}
Remove-Item -Recurse -Force $temp -ErrorAction SilentlyContinue

if ($failed.Count -ne 0)
{
    $message = "clang-tidy failed on $($failed.Count) file(s): $($failed -join ', ')"
    if ($github) { "::error::$message" } else { $message }
    exit 1
}
'clang-tidy: no findings'
