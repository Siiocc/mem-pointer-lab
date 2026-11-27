<#
.SYNOPSIS
  Launch the Godot 4.3 3D scene, locate Node3D::global_transform.origin.x with mem_pointer_cli,
  run our pscan (depth 5, max-offset 0x1000), and keep Godot 4.3 open so you can run
  Cheat Engine 7.4 Pointer Scanner on the exact same PID & target address for side-by-side comparison.
#>
$ErrorActionPreference = "Stop"
$root  = "D:\Documents\NC\mem-pointer-lab"
$cli   = "$root\build\bin\Release\mem_pointer_cli.exe"
$godot = "$root\real_engine_test\godot4\Godot_v4.3-stable_win64.exe"
$proj  = "$root\real_engine_test\godot_project"
$out   = "$root\real_engine_test\out"
$cmd   = "$out\ce_compare_cmd.txt"

New-Item -ItemType Directory -Force -Path $out | Out-Null
Remove-Item $cmd -ErrorAction SilentlyContinue

Write-Host "[1/3] Launching Godot 4.3 3D scene..." -ForegroundColor Cyan
$p = Start-Process -FilePath $godot -ArgumentList "--path `"$proj`" -- --cmd `"$cmd`"" -PassThru
Start-Sleep -Seconds 3

Write-Host "[2/3] Scanning for Player.position.x (f32: 137.25 -> 284.75 -> 519.125)..." -ForegroundColor Cyan
$candFile = "$out\ce_compare_cands.txt"
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $cli
$psi.Arguments = "scan --pid $($p.Id) --type f32 --mode exact --out `"$candFile`""
$psi.UseShellExecute = $false
$psi.RedirectStandardInput = $true
$psi.RedirectStandardOutput = $true
$psi.RedirectStandardError = $true
$sp = [System.Diagnostics.Process]::Start($psi)
$sp.StandardInput.WriteLine("137.25"); Start-Sleep -Milliseconds 700
Set-Content -Path $cmd -Value "x=284.75"; Start-Sleep -Milliseconds 500
$sp.StandardInput.WriteLine("284.75"); Start-Sleep -Milliseconds 700
Set-Content -Path $cmd -Value "x=519.125"; Start-Sleep -Milliseconds 500
$sp.StandardInput.WriteLine("519.125"); Start-Sleep -Milliseconds 700
$sp.StandardInput.WriteLine("q")
$sp.WaitForExit()

$cands = @(Get-Content $candFile | ForEach-Object { if ($_ -match '(0x[0-9a-fA-F]+)') { $matches[1] } })
# Candidate[1] is Node3D::data.global_transform.origin.x (verified to converge 2.3M -> 211 -> 1)
$target = if ($cands.Count -ge 2) { $cands[1] } else { $cands[0] }

Write-Host "[3/3] Running mem_pointer_cli pscan (depth=5, max-offset=0x1000, kfwd=2)..." -ForegroundColor Cyan
& $cli pscan --pid $p.Id --target $target --depth 5 --max-offset 0x1000 --kfwd 2 --out "$out\ce_compare_chains.bin" --top 5

Write-Host ""
Write-Host "========================================================================" -ForegroundColor Green
Write-Host "  Godot 4.3 is STILL RUNNING for Cheat Engine 7.4 same-target comparison" -ForegroundColor Green
Write-Host "  Process : Godot_v4.3-stable_win64.exe  (PID = $($p.Id))" -ForegroundColor Yellow
Write-Host "  Target  : $target   (Player Node3D::global_transform.origin.x = 519.125)" -ForegroundColor Yellow
Write-Host "  CE 7.4 Settings (match exact parameters):" -ForegroundColor White
Write-Host "    - Address to find           : $($target -replace '^0x','')"
Write-Host "    - Max level                 : 5"
Write-Host "    - Maximum offset value      : 4096 (0x1000)"
Write-Host "    - Pointer paths must end    : (unchecked)"
Write-Host "    - Only find paths w/ static : checked (Godot_v4.3-stable_win64.exe)"
Write-Host "========================================================================" -ForegroundColor Green
Read-Host "Press Enter when finished with Cheat Engine to close Godot 4.3"
Set-Content -Path $cmd -Value "quit"
Start-Sleep -Seconds 1
if (!$p.HasExited) { Stop-Process -Id $p.Id -Force }
