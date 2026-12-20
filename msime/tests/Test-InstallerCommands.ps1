#requires -Version 5.1
# Exercise both launch paths using a disposable executable. No desktop IME,
# registry or active profile is used. Run under Windows PowerShell 5.1.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Stage, [Parameter(Mandatory)][string]$TestRoot)
$ErrorActionPreference = 'Stop'
if ($PSVersionTable.PSEdition -ne 'Desktop') { throw 'Use Windows PowerShell 5.1 for this test.' }
$scratch = Join-Path ([IO.Path]::GetFullPath($TestRoot)) ('command test ' + [guid]::NewGuid().ToString('N'))
[IO.Directory]::CreateDirectory($scratch) | Out-Null
$probe = Join-Path $scratch 'Argument Probe.exe'
Add-Type -OutputAssembly $probe -OutputType ConsoleApplication -TypeDefinition @'
using System;
using System.IO;
public class ArgumentProbe {
    public static int Main(string[] args) {
        if (args.Length > 1) return 1;
        string verb = args.Length == 0 ? "" : args[0];
        string tail = Environment.CommandLine.Substring(Environment.CommandLine.LastIndexOf('"') + 1);
        // WinMain skips whitespace between the image name and the first
        // argument. It keeps any whitespace following a verb.
        if (tail.TrimStart(' ', '\t') != verb) return 2;
        File.WriteAllText("arguments.txt", verb);
        return 0;
    }
}
'@
function Test-HostCommands {
    . (Join-Path $PSScriptRoot '..\Activate-Weasel.ps1')
    $server = $probe
    $install = $scratch
    foreach ($quit in @($true, $false)) {
        $p = Start-WeaselImage -Quit:$quit
        try {
            if (-not $p.WaitForExit(5000) -or $p.ExitCode -ne 0) { throw 'Server argument mismatch.' }
        } finally { $p.Dispose() }
        $want = if ($quit) { '/quit' } else { '' }
        if ([IO.File]::ReadAllText("$scratch\arguments.txt") -cne $want) { throw 'Wrong server command.' }
    }
}
function Test-DeploymentCommand {
    [IO.Directory]::CreateDirectory("$scratch\lua") | Out-Null
    [IO.Directory]::CreateDirectory("$scratch\build") | Out-Null
    [IO.File]::WriteAllText("$scratch\lua\moran_blocked_candidates.lua", 'return {}')
    $config = @(
        'patch:'
        '  "engine/filters/@before 4": lua_filter@*msime_filter_v2@msime'
        '  "engine/processors/@after 0": lua_processor@*msime_history*processor'
        "  msime/native_module: 'old.dll'"
    )
    [IO.File]::WriteAllLines("$scratch\moran.custom.yaml", $config)
    . (Join-Path $Stage 'activate.ps1') -UserDir $scratch
    $deployer = $probe
    [IO.File]::WriteAllLines("$scratch\build\moran.schema.yaml", @('msime:', '  dual: true'))
    Invoke-ProfileDeploy ([Text.Encoding]::UTF8.GetBytes("  msime/dual: true"))
    if ([IO.File]::ReadAllText("$scratch\arguments.txt") -cne '/deploy') { throw 'Wrong deploy command.' }
}
Test-HostCommands
Test-DeploymentCommand
Write-Output 'Exact /quit, no-argument start and /deploy commands passed.'
