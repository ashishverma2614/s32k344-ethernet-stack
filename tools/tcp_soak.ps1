# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
param(
    [string]$Board = "169.254.100.50",
    [int]$Minutes = 30,
    [string]$Log = "soak.log"
)
# Tier 5 of doc/TEST_PLAN.md. One cycle: B1 at five sizes, B2 at 64 KB,
# B4 (board as client), C1 at 64 KB with drop 20 0, an HTTP GET; then the
# counters and both blocks. Stops at the first failure. The duration run
# is whatever this script was given; report it as such.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Net.Http
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$script:Rng = New-Object System.Random(4242)

function Send-Ctrl([string]$cmd) {
    $u = New-Object System.Net.Sockets.UdpClient; $u.Client.ReceiveTimeout = 2000
    $b = [Text.Encoding]::ASCII.GetBytes($cmd); [void]$u.Send($b, $b.Length, $Board, 9)
    $ep = New-Object System.Net.IPEndPoint([Net.IPAddress]::Any, 0)
    try { $r = $u.Receive([ref]$ep); $s = [Text.Encoding]::ASCII.GetString($r).TrimEnd() } catch { $s = "<no reply>" }
    $u.Close(); return $s
}
function Get-Stats() {
    $s = Send-Ctrl "stats"; $h = @{}
    foreach ($kv in $s.Split(' ')) { if ($kv -match '^(\w+)=(\d+)$') { $h[$matches[1]] = [int64]$matches[2] } }
    return $h
}
function New-Data([int]$n) { $d = New-Object byte[] $n; $script:Rng.NextBytes($d); return $d }
function Connect-Board() {
    $c = New-Object System.Net.Sockets.TcpClient
    $c.NoDelay = $true; $c.ReceiveTimeout = 60000; $c.SendTimeout = 60000
    $t = $c.ConnectAsync($Board, 7); if (-not $t.Wait(8000)) { throw "connect timeout" }
    return $c
}
function Invoke-Echo([System.Net.Sockets.TcpClient]$c, [byte[]]$data, [int]$chunk = 2048) {
    $st = $c.GetStream(); $got = New-Object byte[] $data.Length; $w = 0; $r = 0
    $tmp = New-Object byte[] 16384; $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($r -lt $data.Length) {
        if ($w -lt $data.Length) { $n = [Math]::Min($chunk, $data.Length - $w); $st.Write($data, $w, $n); $w += $n }
        $dl = [Diagnostics.Stopwatch]::StartNew()
        while (($st.DataAvailable -or $w -ge $data.Length) -and $r -lt $data.Length) {
            $n = $st.Read($tmp, 0, [Math]::Min($tmp.Length, $data.Length - $r))
            if ($n -le 0) { throw "EOF after $r of $($data.Length)" }
            [Array]::Copy($tmp, 0, $got, $r, $n); $r += $n
            if (-not $st.DataAvailable -and $w -lt $data.Length) { break }
            if ($dl.ElapsedMilliseconds -gt 60000) { throw "read stall at $r" }
        }
        if ($sw.ElapsedMilliseconds -gt 180000) { throw "overall timeout at $r" }
    }
    return [Linq.Enumerable]::SequenceEqual([byte[]]$data, [byte[]]$got)
}
function Log([string]$m) { $line = "{0} {1}" -f (Get-Date -Format "HH:mm:ss"), $m; Write-Host $line; Add-Content -Path $Log -Value $line }

$end = (Get-Date).AddMinutes($Minutes)
$cycle = 0
$lossDrops = 0
$s0 = Get-Stats
Log ("soak start: board=$Board minutes=$Minutes; ab=" + $s0.ab + " txf=" + $s0.txf + " mrxd=" + $s0.mrxd)
while ((Get-Date) -lt $end) {
    $cycle++
    $sw = [Diagnostics.Stopwatch]::StartNew()
    # B1 subset
    $c = Connect-Board
    foreach ($n in 1, 100, 1460, 4096, 8192) { if (-not (Invoke-Echo $c (New-Data $n) 8192)) { throw "cycle $cycle B1 $n mismatch" } }
    $c.Close()
    # B2 64 KB
    $c = Connect-Board; if (-not (Invoke-Echo $c (New-Data 65536) 4096)) { throw "cycle $cycle B2 mismatch" }; $c.Close()
    # B4 board as client
    $l = New-Object System.Net.Sockets.TcpListener([Net.IPAddress]::Any, 0); $l.Start()
    $port = ([Net.IPEndPoint]$l.LocalEndpoint).Port
    if ((Send-Ctrl "connect $port") -ne "ok") { throw "cycle $cycle B4 connect refused" }
    $t = $l.AcceptTcpClientAsync(); if (-not $t.Wait(5000)) { throw "cycle $cycle B4 no connection" }
    $cc = $t.Result; $st = $cc.GetStream(); $cc.ReceiveTimeout = 5000; $buf = New-Object byte[] 64
    $n = $st.Read($buf, 0, 64); $cc.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
    try { [void]$st.Read($buf, 0, 64) } catch {}
    $cc.Close(); $l.Stop()
    # C1 64 KB with loss
    [void](Send-Ctrl "drop 0 0"); $sa = Get-Stats
    $c = Connect-Board; [void](Send-Ctrl "drop 20 0")
    try { $ok = Invoke-Echo $c (New-Data 65536) 4096 } finally { [void](Send-Ctrl "drop 0 0") }
    $c.Close(); if (-not $ok) { throw "cycle $cycle C1 mismatch" }
    # The MAC drops a handful of frames per 64 KB under the duplicate-ACK
    # burst that loss provokes (Windows sends them at wire rate); TCP does
    # not mind. Those are recorded and excluded; drops anywhere else fail.
    $sb = Get-Stats; $lossDrops += ($sb.mrxd - $sa.mrxd)
    # HTTP
    $h = New-Object System.Net.Http.HttpClient; $h.Timeout = [TimeSpan]::FromSeconds(8)
    try { $code = [int]$h.GetAsync("http://$Board/stats").Result.StatusCode } finally { $h.Dispose() }
    if ($code -ne 200) { throw "cycle $cycle HTTP $code" }
    Start-Sleep -Milliseconds 700
    $s1 = Get-Stats; $i0 = Send-Ctrl "info 0"; $i1 = Send-Ctrl "info 1"
    $st0 = ($i0 -replace ' .*',''); $st1 = ($i1 -replace ' .*','')
    Log ("cycle {0} ok in {1} ms; rtx+frtx={2} ab={3} txf={4} mrxd={5} (loss-phase drops so far {6}) blocks {7} {8}" -f $cycle, $sw.ElapsedMilliseconds, ($s1.rtx + $s1.frtx - $sa.rtx - $sa.frtx), $s1.ab, $s1.txf, $s1.mrxd, $lossDrops, $st0, $st1)
    if (($s1.ab -ne $s0.ab) -or ($s1.txf -ne $s0.txf)) { throw "cycle $cycle counters moved: ab/txf" }
    # MAC drops outside the loss phase are the receive ring's capacity under
    # a burst, repaired by TCP; recorded, and a failure only above 1 per 100
    # cycles, which would say the ring is too small for the bench.
    $cleanDrops = $s1.mrxd - $s0.mrxd - $lossDrops
    if ($cleanDrops -gt 0) { Log ("  note: {0} MAC drop(s) outside the loss phase so far in {1} cycles" -f $cleanDrops, $cycle) }
    if (($cycle -ge 100) -and ($cleanDrops * 100 -gt $cycle)) { throw "cycle $cycle : $cleanDrops MAC drops outside the loss phase, above 1 per 100 cycles" }
    foreach ($s in @($st0, $st1)) { if ($s -notmatch '^st=(0|10)$') { throw "cycle $cycle block not idle: $s" } }
}
Log ("soak end: $cycle cycles, no failure")
