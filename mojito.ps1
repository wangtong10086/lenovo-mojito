# SPDX-License-Identifier: Apache-2.0
# Windows PowerShell 5.1+ launcher. Argument arrays only, never shell-evaluated strings.
$ErrorActionPreference = "Stop"
Set-StrictMode -Version Latest
$distribution = if ($env:MOJITO_WSL_DISTRO) { $env:MOJITO_WSL_DISTRO } else { "Ubuntu" }
if ($distribution -notmatch '^[a-zA-Z0-9][a-zA-Z0-9_.-]*$') { throw "Invalid WSL distribution name" }
$wslCommand = (Get-Command wsl.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source

function ConvertTo-MojitoLinuxPath {
    param([Parameter(Mandatory=$true)][string]$FilePath)
    if ($FilePath -match '^\\\\(?:wsl\.localhost|wsl\$)\\([^\\]+)\\(.*)$') {
        if ($Matches[1] -ne $distribution) { throw "Choose the repository's WSL distribution with MOJITO_WSL_DISTRO" }
        return ("/" + $Matches[2].Replace('\','/'))
    }
    if ($FilePath.StartsWith('/')) { return $FilePath }
    $full = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($FilePath)
    if ($full -match '^\\\\(?:wsl\.localhost|wsl\$)\\') { return ConvertTo-MojitoLinuxPath -FilePath $full }
    if ($full -notmatch '^[A-Za-z]:\\') { throw "Use a WSL path or a local Windows drive" }
    $linux = & $wslCommand --distribution $distribution --exec /usr/bin/wslpath -a -u $full
    if ($LASTEXITCODE -ne 0 -or -not "$linux".StartsWith('/')) { throw "Unable to map the Windows path" }
    return "$linux"
}

$repo = ConvertTo-MojitoLinuxPath -FilePath $PSScriptRoot
$arguments = [Collections.Generic.List[string]]::new()
$paths = @('--stock','--out','--cache','--factory','--work-root','--previous','--header-cache','--checkout')
$expectPath = $false
$compareMode = $args.Count -gt 0 -and $args[0] -eq 'compare'
foreach ($arg in $args) {
    $word = [string]$arg
    if ($word -match '[\x00\r\n"]') { throw "Unsupported argument" }
    if ($expectPath -or ($compareMode -and $arguments.Count -gt 0 -and -not $word.StartsWith('-'))) {
        $arguments.Add((ConvertTo-MojitoLinuxPath -FilePath $word))
        $expectPath = $false
    } else {
        $arguments.Add($word)
        $expectPath = $paths -contains $word
    }
}
if ($expectPath) { throw "Missing path argument" }
$forward = $arguments.ToArray()
& $wslCommand --distribution $distribution --cd $repo --exec /bin/bash ./mojito @forward
exit $LASTEXITCODE
