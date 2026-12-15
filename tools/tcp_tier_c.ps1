# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
param(
    [string]$Board = "169.254.100.50",
    [string]$Only = "",
    [int]$SocketTimeoutMs = 150000
)
$ErrorActionPreference = "Stop"
$script:Rng = New-Object System.Random(777)

function Send-Ctrl([string]$cmd, [int]$timeoutMs = 1500) {
    $u = New-Object System.Net.Sockets.UdpClient
    $u.Client.ReceiveTimeout = $timeoutMs
    $b = [Text.Encoding]::ASCII.GetBytes($cmd)
    [void]$u.Send($b, $b.Length, $Board, 9)
    $ep = New-Object System.Net.IPEndPoint([Net.IPAddress]::Any, 0)
    try { $r = $u.Receive([ref]$ep); $s = [Text.Encoding]::ASCII.GetString($r).TrimEnd() }
    catch { $s = "<no reply>" }
    $u.Close()
    return $s
}
function Get-Stats() {
    $s = Send-Ctrl "stats"
    $h = @{}
    foreach ($kv in $s.Split(' ')) { if ($kv -match '^(\w+)=(\d+)$') { $h[$matches[1]] = [int64]$matches[2] } }
    # "retransmits" in the criteria means repairs of any kind: RTO or fast.
    $h["rtxall"] = $h["rtx"] + $h["frtx"]
    return $h
}
function Delta($a, $b, [string[]]$keys) {
    $out = @()
    foreach ($k in $keys) { $out += ("{0}={1}" -f $k, ($b[$k] - $a[$k])) }
    return ($out -join " ")
}
function New-Data([int]$n) { $d = New-Object byte[] $n; $script:Rng.NextBytes($d); return $d }
function Connect-Board([int]$timeoutMs = 5000) {
    $c = New-Object System.Net.Sockets.TcpClient
    # Five RTO backoffs from 1 s are 31 s of silence; the criterion is that
    # the transfer completes, so the socket waits well beyond that.
    $c.NoDelay = $true; $c.ReceiveTimeout = $SocketTimeoutMs; $c.SendTimeout = $SocketTimeoutMs
    $t = $c.ConnectAsync($Board, 7)
    if (-not $t.Wait($timeoutMs)) { throw "connect timeout" }
    return $c
}
function Invoke-Echo([System.Net.Sockets.TcpClient]$c, [byte[]]$data, [int]$chunk = 2048, [int]$readTimeoutMs = -1) {
    if ($readTimeoutMs -lt 0) { $readTimeoutMs = $SocketTimeoutMs }
    $st = $c.GetStream()
    $got = New-Object byte[] $data.Length
    $w = 0; $r = 0
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $tmp = New-Object byte[] 16384
    while ($r -lt $data.Length) {
        if ($w -lt $data.Length) { $n = [Math]::Min($chunk, $data.Length - $w); $st.Write($data, $w, $n); $w += $n }
        $deadline = [Diagnostics.Stopwatch]::StartNew()
        while (($st.DataAvailable -or $w -ge $data.Length) -and $r -lt $data.Length) {
            $n = $st.Read($tmp, 0, [Math]::Min($tmp.Length, $data.Length - $r))
            if ($n -le 0) { throw "EOF after $r of $($data.Length)" }
            [Array]::Copy($tmp, 0, $got, $r, $n); $r += $n
            if (-not $st.DataAvailable -and $w -lt $data.Length) { break }
            if ($deadline.ElapsedMilliseconds -gt $readTimeoutMs) { throw "read stall at $r" }
        }
        if ($sw.ElapsedMilliseconds -gt 300000) { throw "overall timeout at $r" }
    }
    $sw.Stop()
    return @{ same = [Linq.Enumerable]::SequenceEqual([byte[]]$data, [byte[]]$got); ms = $sw.ElapsedMilliseconds; bytes = $data.Length }
}
$K = "rtx", "frtx", "bko", "dupr", "dupt", "oooh", "ooom", "oood", "trim", "prb", "synr", "cc", "ab", "dtx", "drx", "mrxd", "mrxe", "mtxe"

function Test-C([string]$name, [string]$drop, [int]$kb, [string]$must) {
    Write-Host "== $name : drop $drop, $kb KB echo"
    [void](Send-Ctrl "drop 0 0")
    $s0 = Get-Stats
    $c = Connect-Board
    [void](Send-Ctrl ("drop " + $drop))
    try { $res = Invoke-Echo $c (New-Data ($kb * 1024)) 4096 }
    finally { [void](Send-Ctrl "drop 0 0") }
    $c.Close()
    Start-Sleep -Milliseconds 500
    $s1 = Get-Stats
    $d = Delta $s0 $s1 $K
    Write-Host ("  same={0}  {1} ms  {2}" -f $res.same, $res.ms, $d)
    if (-not $res.same) { throw "$name FAIL: data" }
    foreach ($m in $must.Split(',')) { if (($s1[$m] - $s0[$m]) -le 0) { throw "$name FAIL: expected $m > 0" } }
    if (($s1.ab - $s0.ab) -ne 0) { throw "$name FAIL: aborted" }
    Write-Host "  $name PASS"
}

function Test-C4() {
    Write-Host "== C4 drop the SYN-ACK"
    [void](Send-Ctrl "drop 0 0")
    $s0 = Get-Stats
    [void](Send-Ctrl "drop 1 0")          # every sequence-consuming segment we send is lost
    $c = New-Object System.Net.Sockets.TcpClient
    $c.NoDelay = $true; $c.ReceiveTimeout = 10000
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $t = $c.ConnectAsync($Board, 7)
    Start-Sleep -Milliseconds 1500
    $mid = Send-Ctrl "info 0"
    [void](Send-Ctrl "drop 0 0")
    $ok = $t.Wait(12000)
    $sw.Stop()
    $s1 = Get-Stats
    Write-Host ("  during loss: {0}" -f $mid)
    Write-Host ("  connected={0} after {1} ms  {2}" -f $ok, $sw.ElapsedMilliseconds, (Delta $s0 $s1 $K))
    if (-not $ok) { throw "C4 FAIL: handshake never completed" }
    $res = Invoke-Echo $c (New-Data 500)
    $c.Close()
    Write-Host ("  echo 500 same={0}" -f $res.same)
    if (-not $res.same) { throw "C4 FAIL: echo" }
    if ((($s1.synr - $s0.synr) + ($s1.rtx - $s0.rtx)) -le 0) { throw "C4 FAIL: no SYN-ACK resend counted" }
    Write-Host "  C4 PASS"
}

function Test-C5() {
    Write-Host "== C5 drop our FIN"
    [void](Send-Ctrl "drop 0 0")
    $c = Connect-Board
    $res = Invoke-Echo $c (New-Data 100)
    $s0 = Get-Stats
    [void](Send-Ctrl "drop 1 0")
    $c.Close()                          # our FIN reaches the board; the board's FIN is lost
    Start-Sleep -Milliseconds 1500
    $mid = Send-Ctrl "info 0"
    [void](Send-Ctrl "drop 0 0")
    Start-Sleep -Seconds 5
    $s1 = Get-Stats
    $end = Send-Ctrl "info 0"
    Write-Host ("  during loss: {0}" -f $mid)
    Write-Host ("  after:       {0}" -f $end)
    Write-Host ("  {0}" -f (Delta $s0 $s1 $K))
    if ($mid -notmatch 'st=9 ') { throw "C5 FAIL: board not in LAST_ACK (9) while its FIN is being lost" }
    if (($s1.rtx - $s0.rtx) -le 0) { throw "C5 FAIL: FIN never retransmitted" }
    if (($s1.cc - $s0.cc) -ne 1) { throw "C5 FAIL: close did not complete cleanly" }
    if ($end -notmatch '^st=0\s*$') { throw "C5 FAIL: block not freed" }
    Write-Host "  C5 PASS"
}

switch ($Only) {
    "C1" { Test-C "C1" "20 0" 256 "rtxall,dtx" }
    "C2" { Test-C "C2" "0 20" 256 "dupt,oooh,drx" }
    "C3" { Test-C "C3" "5 5" 64 "rtx,bko,dtx,drx" }
    "C4" { Test-C4 }
    "C5" { Test-C5 }
    "stats" { Write-Host (Send-Ctrl "stats"); Write-Host (Send-Ctrl "info 0"); Write-Host (Send-Ctrl "info 1") }
    default {
        Test-C "C1" "20 0" 256 "rtxall,dtx"
        Test-C "C2" "0 20" 256 "dupt,oooh,drx"
        Test-C "C3" "5 5" 64 "rtx,bko,dtx,drx"
        Test-C4
        Test-C5
    }
}
