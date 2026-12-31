# Runs the test programs of a folder side by side. The exit code is the number of failed ones.
param([string]$Folder, [string[]]$Groups = @('packets', 'reader', 'formats', 'scan', 'codecs', 'layers', 'clock', 'clocks', 'recovery', 'cut', 'join', 'merge', 'splice', 'passthrough', 'rate', 'channels', 'vbr', 'control', 'standard', 'tables', 'encrypted', 'intervals', 'parts', 'slow', 'gaps', 'splicepoint', 'ui', 'ui_rates'))
$running = @(foreach ($group in ($Groups -split ',')) {
    # Not Start-Process: it loses the exit code of programs that end at once
    $info = New-Object System.Diagnostics.ProcessStartInfo
    $info.FileName = Join-Path (Resolve-Path $Folder) $(if ($group -like 'ui*') { 'ui_tests.exe' } else { 'tscore_tests.exe' })
    $info.Arguments = $group -replace '^ui_?', ''
    $info.UseShellExecute = $false
    [pscustomobject]@{ Group = $group; Process = [System.Diagnostics.Process]::Start($info) }
})
$failed = 0
foreach ($r in $running) {
    if (-not $r.Process.WaitForExit(60000)) {
        $r.Process.Kill()
        Write-Host "$($r.Group): stopped after 60 s"
        ++$failed
    } elseif ($r.Process.ExitCode -ne 0) {
        Write-Host "$($r.Group): FAILED, exit code $($r.Process.ExitCode)"
        ++$failed
    }
}
Write-Host "$($running.Count - $failed) of $($running.Count) test groups passed"
exit $failed
