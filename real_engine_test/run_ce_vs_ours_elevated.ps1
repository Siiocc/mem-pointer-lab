$ErrorActionPreference = "Continue"
$root  = "D:\Documents\NC\mem-pointer-lab"
$cli   = "$root\build\bin\Release\mem_pointer_cli.exe"
$godot = "$root\real_engine_test\godot4\Godot_v4.3-stable_win64.exe"
$proj  = "$root\real_engine_test\godot_project"
$ce    = "C:\Program Files\Cheat Engine 7.4\cheatengine-x86_64-SSE4-AVX2.exe"
$out   = "$root\real_engine_test\out"
$log   = "$out\ce_vs_ours.log"
$cmd   = "$out\ce_bench_cmd.txt"

New-Item -ItemType Directory -Force -Path $out | Out-Null
Remove-Item $log, $cmd -ErrorAction SilentlyContinue
Get-Process -Name "*cheatengine*","Godot*" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

function Log($msg) {
    $ts = (Get-Date).ToString("HH:mm:ss.fff")
    "[$ts] $msg" | Tee-Object -FilePath $log -Append | Out-Null
}

Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName System.Windows.Forms
Add-Type @"
using System;
using System.Runtime.InteropServices;
public class WinUtil {
    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESS_MEMORY_COUNTERS_EX {
        public uint cb;
        public uint PageFaultCount;
        public UIntPtr PeakWorkingSetSize;
        public UIntPtr WorkingSetSize;
        public UIntPtr QuotaPeakPagedPoolUsage;
        public UIntPtr QuotaPagedPoolUsage;
        public UIntPtr QuotaPeakNonPagedPoolUsage;
        public UIntPtr QuotaNonPagedPoolUsage;
        public UIntPtr PagefileUsage;
        public UIntPtr PeakPagefileUsage;
        public UIntPtr PrivateUsage;
    }
    [DllImport("psapi.dll", SetLastError=true)]
    public static extern bool GetProcessMemoryInfo(IntPtr hProcess, out PROCESS_MEMORY_COUNTERS_EX pmc, uint cb);
    [DllImport("user32.dll")]
    public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")]
    public static extern IntPtr GetDlgItem(IntPtr hDlg, int nIDDlgItem);
    [DllImport("user32.dll", CharSet=CharSet.Auto)]
    public static extern bool PostMessage(IntPtr hWnd, uint Msg, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll", CharSet=CharSet.Auto)]
    public static extern IntPtr SendMessage(IntPtr hWnd, uint Msg, IntPtr wParam, string lParam);
    [DllImport("user32.dll", CharSet=CharSet.Auto)]
    public static extern int GetClassName(IntPtr hWnd, System.Text.StringBuilder lpClassName, int nMaxCount);
    [DllImport("user32.dll")]
    public static extern int GetDlgCtrlID(IntPtr hWnd);
    public delegate bool EnumWinProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")]
    public static extern bool EnumChildWindows(IntPtr hWndParent, EnumWinProc lpEnumFunc, IntPtr lParam);

    [DllImport("user32.dll")]
    public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")]
    public static extern bool SetWindowPos(IntPtr hWnd, IntPtr hWndInsertAfter, int X, int Y, int cx, int cy, uint uFlags);
    [DllImport("user32.dll")]
    public static extern bool SetCursorPos(int X, int Y);
    [DllImport("user32.dll")]
    public static extern void mouse_event(uint dwFlags, int dx, int dy, uint dwData, UIntPtr dwExtraInfo);
    public static void ClickAt(int x, int y) {
        SetCursorPos(x, y);
        System.Threading.Thread.Sleep(50);
        mouse_event(0x0002 /*LEFTDOWN*/, 0, 0, 0, UIntPtr.Zero);
        System.Threading.Thread.Sleep(30);
        mouse_event(0x0004 /*LEFTUP*/, 0, 0, 0, UIntPtr.Zero);
    }
    public static IntPtr[] FindSaveHandles(IntPtr hDlg) {
        IntPtr hEdit = IntPtr.Zero;
        IntPtr hSave = IntPtr.Zero;
        EnumChildWindows(hDlg, (h, lp) => {
            var sb = new System.Text.StringBuilder(128);
            GetClassName(h, sb, 128);
            string cls = sb.ToString();
            int id = GetDlgCtrlID(h);
            if (cls == "Edit" && id == 1001) hEdit = h;
            if (cls == "Button" && id == 1) hSave = h;
            return true;
        }, IntPtr.Zero);
        return new IntPtr[] { hEdit, hSave };
    }

    public static bool ClickDlgBtn(IntPtr hDlg, int id) {
        IntPtr hBtn = GetDlgItem(hDlg, id);
        if (hBtn != IntPtr.Zero) {
            PostMessage(hBtn, 0x00F5 /*BM_CLICK*/, IntPtr.Zero, IntPtr.Zero);
            return true;
        }
        return false;
    }
    public static double[] GetPeakMiB(IntPtr h) {
        PROCESS_MEMORY_COUNTERS_EX pmc = new PROCESS_MEMORY_COUNTERS_EX();
        pmc.cb = (uint)Marshal.SizeOf(typeof(PROCESS_MEMORY_COUNTERS_EX));
        if (GetProcessMemoryInfo(h, out pmc, pmc.cb)) {
            return new double[] {
                (double)pmc.PeakWorkingSetSize.ToUInt64() / (1024.0 * 1024.0),
                (double)pmc.PeakPagefileUsage.ToUInt64() / (1024.0 * 1024.0)
            };
        }
        return new double[] { 0.0, 0.0 };
    }
    [DllImport("user32.dll", SetLastError=true)]
    public static extern IntPtr OpenInputDesktop(uint dwFlags, bool fInherit, uint dwDesiredAccess);
    [DllImport("user32.dll")]
    public static extern bool CloseDesktop(IntPtr hDesktop);
    [DllImport("user32.dll")]
    public static extern bool SwitchDesktop(IntPtr hDesktop);
    // 锁屏/安全桌面/无交互会话时 OpenInputDesktop 或 SwitchDesktop 失败，CE 的保存对话框将无法提交
    [DllImport("user32.dll", CharSet=CharSet.Auto)]
    public static extern int GetWindowText(IntPtr hWnd, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll")]
    public static extern bool IsWindow(IntPtr hWnd);
    // 非保存框（消息框）的全部静态文本
    public static string DialogText(IntPtr hDlg) {
        var all = new System.Text.StringBuilder();
        EnumChildWindows(hDlg, (h, lp) => {
            var c = new System.Text.StringBuilder(64); GetClassName(h, c, 64);
            if (c.ToString() == "Static") { var t = new System.Text.StringBuilder(1024); GetWindowText(h, t, 1024); if (t.Length > 0) all.Append(t).Append(' '); }
            return true;
        }, IntPtr.Zero);
        return all.ToString().Trim();
    }
    public static IntPtr FirstButton(IntPtr hDlg) {
        IntPtr r = IntPtr.Zero;
        EnumChildWindows(hDlg, (h, lp) => {
            var c = new System.Text.StringBuilder(64); GetClassName(h, c, 64);
            if (r == IntPtr.Zero && c.ToString() == "Button") r = h;
            return true;
        }, IntPtr.Zero);
        return r;
    }
    public static bool DesktopIsInteractive() {
        IntPtr h = OpenInputDesktop(0, false, 0x0100 /*DESKTOP_SWITCHDESKTOP*/);
        if (h == IntPtr.Zero) return false;
        bool ok = SwitchDesktop(h);
        CloseDesktop(h);
        return ok;
    }
}
"@

[WinUtil]::SetProcessDPIAware() | Out-Null
Log "=== Starting Head-to-Head Benchmark: mem_pointer_cli vs Cheat Engine 7.4 on Godot 4.3 ==="
if (-not [WinUtil]::DesktopIsInteractive()) {
    Log "ERROR: input desktop is locked / non-interactive; CE's save dialog cannot be submitted. Unlock the screen and rerun."
    exit 3
}

# 1. Launch Godot 4.3
$gp = Start-Process -FilePath $godot -ArgumentList "--path `"$proj`" -- --cmd `"$cmd`"" -PassThru
Start-Sleep -Seconds 5
if ($gp.HasExited) { Log "ERROR: Godot exited early"; exit 1 }
Log "Godot 4.3 launched PID=$($gp.Id)"

# 2. Scan for Player.position.x (f32: 137.25 -> 284.75 -> 519.125)
$candFile = "$out\ce_bench_cands.txt"
$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = $cli
$psi.Arguments = "scan --pid $($gp.Id) --type f32 --mode exact --out `"$candFile`""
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
$targetHex = $cands[0]
$candInts = @($cands | ForEach-Object { [Convert]::ToUInt64($_, 16) })
for ($i = 0; $i -lt $candInts.Count; $i++) {
    if ($candInts -contains ($candInts[$i] + 0x30)) {
        $targetHex = $cands[$i]
        break
    }
}
$targetBare = $targetHex -replace '^0x',''
Log "Target address (Node3D::global_transform.origin.x): $targetHex (from $($cands.Count) candidates)"

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)

# CE 的指针图只收录 Scan_MEM_PRIVATE/IMAGE/MAPPED 允许的区域（pointervaluelist.pas）。
# 本机从未保存过 CE 设置 -> 三项均为 false -> "在指定区域未找到内存"。写入 CE 默认值：私有+映像，不含映射。
$ceKey = "HKCU:\Software\Cheat Engine"
if (-not (Test-Path $ceKey)) { New-Item -Path $ceKey | Out-Null }   # 不能 -Force：会删掉已有键里的全部设置
Set-ItemProperty -Path $ceKey -Name "MEM_PRIVATE" -Value 1 -Type DWord
Set-ItemProperty -Path $ceKey -Name "MEM_IMAGE"   -Value 1 -Type DWord
Set-ItemProperty -Path $ceKey -Name "MEM_MAPPED"  -Value 0 -Type DWord
# btnOkClick 第一次会弹"不使用比较文件"的提醒框，会被当成错误；标记为已提醒过
$psKey = "$ceKey\TfrmPointerScannerSettings"
if (-not (Test-Path $psKey)) { New-Item -Path $psKey | Out-Null }
Set-ItemProperty -Path $psKey -Name "warnedAboutDisablingInstantRescan" -Value 1 -Type DWord
Log "CE memory types set: MEM_PRIVATE=1 MEM_IMAGE=1 MEM_MAPPED=0"

$allRuns = @()

function Get-Median($arr) {
    $valid = @($arr | Where-Object { $_ -ne $null } | Sort-Object)
    if ($valid.Count -eq 0) { return $null }
    $mid = [int][math]::Floor($valid.Count / 2)
    if ($valid.Count % 2 -eq 1) { return [math]::Round([double]$valid[$mid], 2) }
    return [math]::Round(([double]$valid[$mid - 1] + [double]$valid[$mid]) / 2.0, 2)
}

foreach ($cfg in @(
    @{ name="d5_0x800";  depth=5; maxOffHex="0x800";  maxOffDec=2048; reps=5; timeoutSec=90 },
    @{ name="d5_0x1000"; depth=5; maxOffHex="0x1000"; maxOffDec=4096; reps=5; timeoutSec=90 },
    @{ name="d6_0x800";  depth=6; maxOffHex="0x800";  maxOffDec=2048; reps=3; timeoutSec=90 }
)) {
    $name = $cfg.name
    $depth = $cfg.depth
    $maxOffHex = $cfg.maxOffHex
    $maxOffDec = $cfg.maxOffDec
    $reps = $cfg.reps
    $ceTimeoutSec = $cfg.timeoutSec

    for ($rep = 1; $rep -le $reps; $rep++) {
    # --- A. Run mem_pointer_cli ---
    Log "--- [$name rep $rep/$reps] Running mem_pointer_cli (depth=$depth, max_offset=$maxOffHex, 24T, kfwd=2) ---"
    $ourOut = "$out\ours_${name}_r${rep}.bin"
    Remove-Item $ourOut -ErrorAction SilentlyContinue
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $pOurs = Start-Process -FilePath $cli -ArgumentList "pscan --pid $($gp.Id) --target $targetHex --depth $depth --max-offset $maxOffHex --kfwd 2 --threads 24 --out `"$ourOut`" --top 3" -NoNewWindow -PassThru -RedirectStandardOutput "$out\ours_${name}_r${rep}_stdout.txt" -RedirectStandardError "$out\ours_${name}_r${rep}_stderr.txt"
    $ourPeakWS = 0.0; $ourPeakPF = 0.0
    while (-not $pOurs.HasExited) {
        $m = [WinUtil]::GetPeakMiB($pOurs.Handle)
        if ($m[0] -gt $ourPeakWS) { $ourPeakWS = $m[0] }
        if ($m[1] -gt $ourPeakPF) { $ourPeakPF = $m[1] }
        Start-Sleep -Milliseconds 15
    }
    $m = [WinUtil]::GetPeakMiB($pOurs.Handle)
    if ($m[0] -gt $ourPeakWS) { $ourPeakWS = $m[0] }
    if ($m[1] -gt $ourPeakPF) { $ourPeakPF = $m[1] }
    $sw.Stop()
    $ourWallMs = [math]::Round($sw.Elapsed.TotalMilliseconds, 1)
    $ourStd = Get-Content "$out\ours_${name}_r${rep}_stdout.txt" -Raw
    $ourSolveMs = if ($ourStd -match ';\s*(\d+\.\d+)\s*ms total') { [double]$matches[1] } else { 0.0 }
    $ourE2eMs   = if ($ourStd -match 'end-to-end\s+(\d+(\.\d+)?)\s*ms') { [double]$matches[1] } else { 0.0 }
    $ourChains  = if ($ourStd -match '(\d+)\s+pointer chain\(s\)') { [int64]$matches[1] } else { 0 }
    $ceChainExpr = ""
    if ($ourStd -match '"([^"]+)"\+0x([0-9A-Fa-f]+)\s*->\s*\[([^\]]+)\]') {
        $expr = "$($matches[1])+$($matches[2])"
        foreach ($o in ($matches[3] -split ',')) { $expr = "[$expr]+" + ($o.Trim() -replace '^0x','') }
        $ceChainExpr = $expr
    }
    $ourFileMB  = if (Test-Path $ourOut) { [math]::Round((Get-Item $ourOut).Length / 1MB, 2) } else { 0.0 }
    Remove-Item $ourOut -ErrorAction SilentlyContinue
    Log "mem_pointer_cli [$name r$rep]: e2e=${ourE2eMs}ms, solve=${ourSolveMs}ms, wall=${ourWallMs}ms, chains=$ourChains, peakWS=$([math]::Round($ourPeakWS,1))MiB, peakPF=$([math]::Round($ourPeakPF,1))MiB, file=${ourFileMB}MiB"

    # --- B. Run Cheat Engine 7.4 ---
    Log "--- [$name rep $rep/$reps] Running Cheat Engine 7.4 (depth=$depth, max_offset=$maxOffDec, 24T, static only) ---"
    $cePtr = "$out\ce_${name}_r${rep}.PTR"
    $ceRes = "$out\ce_${name}_r${rep}_res.txt"
    $ceCt  = "$out\ce_${name}_r${rep}.CT"
    Remove-Item "$out\ce_${name}_r${rep}*.PTR*", $ceRes -ErrorAction SilentlyContinue

    $ctXml = @"
<?xml version="1.0" encoding="utf-8"?>
<CheatTable CheatEngineTableVersion="42">
  <CheatEntries/>
  <UserdefinedSymbols/>
  <LuaScript>
local resPath = [[$ceRes]]
local targetPid = $($gp.Id)
local targetAddr = "$targetBare"
local ourChain = [=[$ceChainExpr]=]
local maxLevel = "$depth"
local maxOffset = "$maxOffDec"
local ptrPath = [[$cePtr]]

local function writeRes(msg)
  local f = io.open(resPath, "a")
  if f then f:write(msg .. "\n"); f:close() end
end

writeRes("LUA_LOADED pid=" .. tostring(targetPid))

local t0 = createTimer(nil)
t0.Interval = 500
t0.OnTimer = function(tm)
  tm.destroy()
  openProcess(targetPid)
  local okS, sf = pcall(getSettingsForm)
  if okS and sf then
    writeRes("MEMTYPES private=" .. tostring(sf.cbMemPrivate.Checked) .. " image=" .. tostring(sf.cbMemImage.Checked) ..
             " mapped=" .. tostring(sf.cbMemMapped.Checked))
  end
  writeRes("OPENED_PROCESS pid=" .. tostring(getOpenedProcessID()) .. " handle=" .. tostring(getOpenedProcessHandle()) ..
           " is64=" .. tostring(targetIs64Bit()))
  -- 诊断：CE 自己通过 VirtualQueryEx 看到的内存区域（指针扫描就是从这里取区域的）
  local ok, regs = pcall(enumMemoryRegions)
  if ok and regs then
    local n, commit, rw, priv, img, mapped, bytes = #regs, 0, 0, 0, 0, 0, 0
    for _, r in ipairs(regs) do
      if r.State == 0x1000 then
        commit = commit + 1
        local pr = r.Protect or 0
        if (pr // 0x100) % 2 == 0 and pr % 2 == 0 then  -- not PAGE_GUARD, not PAGE_NOACCESS
          rw = rw + 1; bytes = bytes + (r.RegionSize or 0)
          if r.Type == 0x20000 then priv = priv + 1 elseif r.Type == 0x1000000 then img = img + 1 elseif r.Type == 0x40000 then mapped = mapped + 1 end
        end
      end
    end
    writeRes(string.format("REGIONS total=%d commit=%d readable=%d (private=%d image=%d mapped=%d) readable_mib=%.1f", n, commit, rw, priv, img, mapped, bytes / 1048576))
  else
    writeRes("REGIONS enum_failed " .. tostring(regs))
  end
  local al = getAddressList()
  local mr = al.createMemoryRecord()
  mr.Address = targetAddr
  al.SelectedRecord = mr

  local startTick = 0
  local scanStarted = false
  local doneTick = nil
  local clickedOk = false

  local poller = createTimer(nil)
  poller.Interval = 100
  poller.OnTimer = function(pt)
    if not clickedOk then
      for i = 0, getFormCount() - 1 do
        local frm = getForm(i)
        if tostring(frm.ClassName) == "Tfrmpointerscanner" then
          frm.SaveDialog1.InitialDir = [[$out]]
          frm.SaveDialog1.FileName = "ce_${name}_r${rep}.PTR"
        end
        if tostring(frm.ClassName) == "TfrmPointerScannerSettings" and frm.Visible then
          clickedOk = true
          frm.cbAddress.Text = targetAddr
          frm.editMaxLevel.Text = maxLevel
          frm.editStructsize.Text = maxOffset
          frm.edtThreadcount.Text = "24"
          frm.cbStaticOnly.Checked = true
          frm.cbIncludeSystemModules.Checked = false
          frm.cbStaticStacks.Checked = false
          frm.cbNoLoop.Checked = true
          frm.CbAlligned.Checked = true
          -- 上次会话残留的选项会让 CE 找不到内存区域；全部复位为默认
          frm.rbFindAddress.Checked = true
          for _, n in ipairs({"cbUseLoadedPointermap","cbCompareToOtherPointermaps","cbHeapOnly","cbUseHeapData",
                              "cbOnlyOneStatic","cbNoReadOnly","cbAcceptNonModuleVtable","cbClassPointersOnly",
                              "cbStackOnly","cbLimitScanToRegionFile","cbNegativeOffsets","cbMustStartWithBase",
                              "cbMustEndWithSpecificOffset","cbMaxOffsetsPerNode","cbAllowRuntimeWorkers","cbConnectToNode"}) do
            if frm[n] ~= nil then frm[n].Checked = false end
          end
          frm.edtReverseStart.Text = "0000000000000000"
          frm.edtReverseStop.Text = "7FFFFFFFFFFFFFFF"
          writeRes("CFG reverse=" .. frm.edtReverseStart.Text .. "-" .. frm.edtReverseStop.Text ..
                   " base=" .. tostring(frm.edtBaseFrom.Text) .. "-" .. tostring(frm.edtBaseTo.Text) ..
                   " level=" .. frm.editMaxLevel.Text .. " size=" .. frm.editStructsize.Text)
          startTick = getTickCount()
          writeRes("SETTINGS_APPLIED tick=" .. tostring(startTick))
          -- 必须走 btnOkClick：start/stop/目标地址等参数只在 OK 的处理函数里计算（PointerscannerSettingsFrm.pas）。
          -- 直接设 ModalResult 会让扫描区间保持 0-0 -> "在指定区域未找到内存"
          frm.btnOk.doClick()
          break
        end
      end
    else
      for i = 0, getFormCount() - 1 do
        local frm = getForm(i)
        if tostring(frm.ClassName) == "Tfrmpointerscanner" then
          local progVis = frm.pnlProgress.Visible
          local cap = tostring(frm.Caption)
          if progVis and not scanStarted then
            scanStarted = true
            startTick = getTickCount()
            writeRes("SCAN_STARTED tick=" .. tostring(startTick))
          elseif scanStarted and (not progVis) and doneTick == nil then
            doneTick = getTickCount()
            writeRes("SCAN_END elapsed_ms=" .. tostring(doneTick - startTick) .. " lv_count_now=" .. tostring(frm.lvResults.Items.Count))
          elseif doneTick ~= nil and getTickCount() - doneTick > 6000 then
            -- 不要立刻关 CE：结果文件打开/加载在 doneui 之后，给它 6 秒并记录最终数量和文件大小
            local f = io.open(ptrPath, "rb")
            local sz = -1
            if f then sz = f:seek("end"); f:close() end
            writeRes("SCAN_DONE elapsed_ms=" .. tostring(doneTick - startTick) .. " caption=" .. cap ..
                     " lv_count=" .. tostring(frm.lvResults.Items.Count) .. " ptr_bytes=" .. tostring(sz))
            pt.destroy()
            closeCE()
            return
          end
        end
      end
    end
  end

  -- 符号/模块列表在 openProcess 后异步加载；未加载完时没有任何地址被判为"静态"，结果恒为 0
  local okR = pcall(reinitializeSymbolhandler, true)
  local mods = enumModules() or {}
  local mainBase = getAddressSafe("Godot_v4.3-stable_win64.exe")
  writeRes("MODULES n=" .. tostring(#mods) .. " main_base=" .. string.format("%X", mainBase or 0) .. " reinit=" .. tostring(okR))
  if ourChain ~= "" then
    local a = getAddressSafe(ourChain)
    writeRes("CHAINCHECK expr=" .. ourChain .. " -> " .. string.format("%X", a or 0) ..
             (a and string.format("%X", a) == string.upper(targetAddr):gsub("^0+", "") and " MATCH" or " MISMATCH"))
  end
  getMainForm().Pointerscanforthisaddress1.doClick()
end
</LuaScript>
</CheatTable>
"@
    [System.IO.File]::WriteAllText($ceCt, $ctXml, $utf8NoBom)

    $ceSw = [System.Diagnostics.Stopwatch]::StartNew()
    $pCE = Start-Process -FilePath $ce -ArgumentList "`"$ceCt`"" -PassThru
    $cePeakWS = 0.0; $cePeakPF = 0.0
    $scanStartedFlag = $false
    $invokedDlgs = @{}
    $rootEl = [System.Windows.Automation.AutomationElement]::RootElement

    $deadline = [DateTime]::Now.AddSeconds($ceTimeoutSec)
    while (-not $pCE.HasExited -and [DateTime]::Now -lt $deadline) {
        $m = [WinUtil]::GetPeakMiB($pCE.Handle)
        if ($m[0] -gt $cePeakWS) { $cePeakWS = $m[0] }
        if ($m[1] -gt $cePeakPF) { $cePeakPF = $m[1] }

        if (Test-Path $ceRes) {
            $txt = Get-Content $ceRes -Raw
            if ($txt -match "SCAN_STARTED|SCAN_DONE") { $scanStartedFlag = $true }
            if ($txt -match "SCAN_DONE") { Start-Sleep -Milliseconds 100; continue }   # 扫描后的错误框也要抓
            if ($txt -match "SETTINGS_APPLIED") {
                $condPid = New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ProcessIdProperty, $pCE.Id)
                $wins = $rootEl.FindAll([System.Windows.Automation.TreeScope]::Children, $condPid)
                $handledDlg = $false
                foreach ($w in $wins) {
                    $dlg = $null
                    if ($w.Current.ClassName -eq "#32770") { $dlg = $w }
                    else { $dlg = $w.FindFirst([System.Windows.Automation.TreeScope]::Descendants, (New-Object System.Windows.Automation.PropertyCondition([System.Windows.Automation.AutomationElement]::ClassNameProperty, "#32770"))) }
                    if ($dlg) {
                        $hDlg = [IntPtr]$dlg.Current.NativeWindowHandle
                        $hs = [WinUtil]::FindSaveHandles($hDlg)
                        if ($invokedDlgs.ContainsKey([int64]$hDlg)) { Start-Sleep -Milliseconds 500; break }
                        $invokedDlgs[[int64]$hDlg] = $true
                        if ($hs[0] -ne [IntPtr]::Zero -and $hs[1] -ne [IntPtr]::Zero) {
                            # 保存框：直接发 Win32 消息（该对话框不支持 UIA Value/Invoke 模式）
                            [WinUtil]::SendMessage($hs[0], 0x000C <#WM_SETTEXT#>, [IntPtr]::Zero, $cePtr) | Out-Null
                            Start-Sleep -Milliseconds 150
                            [WinUtil]::PostMessage($hs[1], 0x00F5 <#BM_CLICK#>, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null
                            Log "SaveDialog -> WM_SETTEXT($cePtr) + BM_CLICK(Save)"
                        } else {
                            # 其他 #32770 = CE 消息框（多为扫描错误）：记录原文、点掉、结束本轮
                            $msg = [WinUtil]::DialogText($hDlg)
                            if (-not $msg) {
                                # LCL 消息框的正文不是 Static 控件，改用 UIA 读取所有子元素名称
                                try {
                                    $names = $dlg.FindAll([System.Windows.Automation.TreeScope]::Descendants, [System.Windows.Automation.Condition]::TrueCondition) |
                                             ForEach-Object { $_.Current.Name } | Where-Object { $_ }
                                    $msg = (@($dlg.Current.Name) + $names) -join ' / '
                                } catch { $msg = "uia_failed: $_" }
                            }
                            Log "CE dialog: '$msg'"
                            Add-Content -Path $ceRes -Value "CE_ERROR $msg" -Encoding UTF8
                            $b = [WinUtil]::FirstButton($hDlg)
                            if ($b -ne [IntPtr]::Zero) { [WinUtil]::PostMessage($b, 0x00F5, [IntPtr]::Zero, [IntPtr]::Zero) | Out-Null }
                            Start-Sleep -Milliseconds 800
                            Stop-Process -Id $pCE.Id -Force -ErrorAction SilentlyContinue
                        }
                        $handledDlg = $true
                        Start-Sleep -Milliseconds 1000
                        break
                    }
                }
            }
        }
        Start-Sleep -Milliseconds 100
    }
    $ceSw.Stop()
    if (-not $pCE.HasExited) {
        Log "WARNING: CE did not finish within ${ceTimeoutSec}s, terminating..."
        Stop-Process -Id $pCE.Id -Force -ErrorAction SilentlyContinue
    }
    $ceResTxt = if (Test-Path $ceRes) { Get-Content $ceRes -Raw } else { "" }
    Log "CE [$name] raw result: $($ceResTxt.Trim())"
    # 只有 SCAN_DONE 才有有效扫描时间；否则记为空，绝不用墙钟时间冒充
    $ceStatus = if ($ceResTxt -match 'CE_ERROR') { "CE_ERROR" } elseif ($ceResTxt -match 'SCAN_DONE') { "OK" } elseif ($ceResTxt -match 'SCAN_STARTED') { "TIMEOUT(>${ceTimeoutSec}s)" } else { "BLOCKED_BEFORE_SCAN" }
    $ceScanMs = if ($ceStatus -eq "OK" -and $ceResTxt -match 'elapsed_ms=(\d+)') { [double]$matches[1] } else { $null }
    $ceResults = if ($ceResTxt -match 'lv_count=(\d+)') { [int64]$matches[1] } else { $null }
    $cePtrBytes = (Get-ChildItem "$out\ce_${name}_r${rep}*.PTR*" -ErrorAction SilentlyContinue | Measure-Object -Property Length -Sum).Sum
    $ceFileMB = if ($cePtrBytes) { [math]::Round($cePtrBytes / 1MB, 2) } else { 0.0 }
    Remove-Item "$out\ce_${name}_r${rep}*.PTR*" -ErrorAction SilentlyContinue
    Log "Cheat Engine 7.4 [$name r$rep]: status=$ceStatus, scan=${ceScanMs}ms, results=$ceResults, peakWS=$([math]::Round($cePeakWS,1))MiB, peakPF=$([math]::Round($cePeakPF,1))MiB, ptrFile=${ceFileMB}MiB"

    $allRuns += [PSCustomObject]@{
        config           = $name
        rep              = $rep
        depth            = $depth
        max_offset       = $maxOffHex
        ours_solve_ms    = $ourSolveMs
        ours_e2e_ms      = $ourE2eMs
        ours_wall_ms     = $ourWallMs
        ours_peak_ws_mib = [math]::Round($ourPeakWS, 1)
        ours_peak_pf_mib = [math]::Round($ourPeakPF, 1)
        ours_chains      = $ourChains
        ours_file_mib    = $ourFileMB
        ce_status        = $ceStatus
        ce_scan_ms       = $ceScanMs
        ce_results       = $ceResults
        ce_peak_ws_mib   = [math]::Round($cePeakWS, 1)
        ce_peak_pf_mib   = [math]::Round($cePeakPF, 1)
        ce_file_mib      = $ceFileMB
        ce_raw           = ($ceResTxt.Trim() -replace '[\r\n]+', ' | ')
    }
    } # end rep loop
}

$allRuns | Export-Csv -Path "$root\results\bench_godot4_vs_ce_runs.csv" -NoTypeInformation -Encoding UTF8
Log "Saved $root\results\bench_godot4_vs_ce_runs.csv ($($allRuns.Count) rows)"

$medians = @()
foreach ($grp in ($allRuns | Group-Object config)) {
    $rows = @($grp.Group)
    $okCe = @($rows | Where-Object { $_.ce_status -eq "OK" })
    $medOursSolve = Get-Median ($rows | ForEach-Object { $_.ours_solve_ms })
    $medOursE2e   = Get-Median ($rows | ForEach-Object { $_.ours_e2e_ms })
    $medOursWall  = Get-Median ($rows | ForEach-Object { $_.ours_wall_ms })
    $medCeScan    = Get-Median ($okCe | ForEach-Object { $_.ce_scan_ms })
    $speedupE2e   = if ($medCeScan -and $medOursE2e -gt 0) { [math]::Round($medCeScan / $medOursE2e, 2) } else { $null }
    $speedupSolve = if ($medCeScan -and $medOursSolve -gt 0) { [math]::Round($medCeScan / $medOursSolve, 2) } else { $null }
    $medians += [PSCustomObject]@{
        config           = $grp.Name
        depth            = $rows[0].depth
        max_offset       = $rows[0].max_offset
        reps             = $rows.Count
        ce_ok_reps       = $okCe.Count
        ours_solve_ms    = $medOursSolve
        ours_e2e_ms      = $medOursE2e
        ours_wall_ms     = $medOursWall
        ours_peak_ws_mib = Get-Median ($rows | ForEach-Object { $_.ours_peak_ws_mib })
        ours_peak_pf_mib = Get-Median ($rows | ForEach-Object { $_.ours_peak_pf_mib })
        ours_chains      = [int64](Get-Median ($rows | ForEach-Object { $_.ours_chains }))
        ours_file_mib    = Get-Median ($rows | ForEach-Object { $_.ours_file_mib })
        ce_status        = if ($okCe.Count -gt 0) { "OK($($okCe.Count)/$($rows.Count))" } else { $rows[0].ce_status }
        ce_scan_ms       = $medCeScan
        ce_results       = if ($okCe.Count -gt 0) { [int64](Get-Median ($okCe | ForEach-Object { $_.ce_results })) } else { $null }
        ce_peak_ws_mib   = Get-Median ($rows | ForEach-Object { $_.ce_peak_ws_mib })
        ce_peak_pf_mib   = Get-Median ($rows | ForEach-Object { $_.ce_peak_pf_mib })
        ce_file_mib      = Get-Median ($okCe | ForEach-Object { $_.ce_file_mib })
        speedup_e2e      = $speedupE2e
        speedup_solve    = $speedupSolve
    }
}
$medians | Export-Csv -Path "$root\results\bench_godot4_vs_ce.csv" -NoTypeInformation -Encoding UTF8
Log "Saved $root\results\bench_godot4_vs_ce.csv (medians)"

Set-Content -Path $cmd -Value "quit"
Start-Sleep -Seconds 1
if (!$gp.HasExited) { Stop-Process -Id $gp.Id -Force -ErrorAction SilentlyContinue }
Log "=== Benchmark Complete ==="
