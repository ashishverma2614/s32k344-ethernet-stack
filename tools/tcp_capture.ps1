# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
param(
    [string]$Board = "169.254.158.50",
    [string]$OutDir = "."
)
# Captures three exchanges from the board's segment trace ring, for the
# teaching chapter: a whole connection, a loss repaired by the timer and by
# duplicate ACKs, and a lost SYN-ACK. Each is saved as text.
$ErrorActionPreference = "Stop"
function Send-Ctrl([string]$cmd) {
    $u = New-Object System.Net.Sockets.UdpClient; $u.Client.ReceiveTimeout = 2000
    $b = [Text.Encoding]::ASCII.GetBytes($cmd); [void]$u.Send($b, $b.Length, $Board, 9)
    $ep = New-Object System.Net.IPEndPoint([Net.IPAddress]::Any, 0)
    try { $r = $u.Receive([ref]$ep); $s = [Text.Encoding]::ASCII.GetString($r).TrimEnd() } catch { $s = "<no reply>" }
    $u.Close(); return $s
}
function Get-Trace([int]$n) { return (Send-Ctrl "trace $n") }
function New-Data([int]$n) { $d = New-Object byte[] $n; (New-Object System.Random(99)).NextBytes($d); return $d }
function Invoke-Echo([System.Net.Sockets.TcpClient]$c, [byte[]]$data) {
    $st = $c.GetStream(); $got = New-Object byte[] $data.Length; $r = 0
    $st.Write($data, 0, $data.Length)
    $tmp = New-Object byte[] 16384; $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($r -lt $data.Length) {
        $n = $st.Read($tmp, 0, [Math]::Min($tmp.Length, $data.Length - $r))
        if ($n -le 0) { throw "EOF" }
        [Array]::Copy($tmp, 0, $got, $r, $n); $r += $n
        if ($sw.ElapsedMilliseconds -gt 30000) { throw "timeout" }
    }
    return [Linq.Enumerable]::SequenceEqual([byte[]]$data, [byte[]]$got)
}

# 1. A whole connection: open, 100 bytes each way, board closes first, we close.
[void](Send-Ctrl "drop 0 0")
$c = New-Object System.Net.Sockets.TcpClient; $c.NoDelay = $true; $c.Connect($Board, 7)
$lport = ([Net.IPEndPoint]$c.Client.LocalEndPoint).Port
$ok = Invoke-Echo $c (New-Data 100)
$blk = -1; foreach ($k in 0, 1) { if ((Send-Ctrl "info $k") -match ("st=4 rport=" + $lport + " ")) { $blk = $k } }
[void](Send-Ctrl "close $blk")
$c.ReceiveTimeout = 3000; $buf = New-Object byte[] 16
try { [void]$c.GetStream().Read($buf, 0, 16) } catch {}
$c.Client.Shutdown([Net.Sockets.SocketShutdown]::Send); Start-Sleep -Milliseconds 300
$c.Close(); Start-Sleep -Milliseconds 500
$t1 = Get-Trace 14
Set-Content -Path (Join-Path $OutDir "trace_connection.txt") -Value $t1
Write-Host "1. connection (echo ok=$ok, our port $lport):`n$t1"

# 2. Loss: every 4th segment the board sends is discarded. 12000 bytes echo
#    = 9 segments out; the 4th is lost, 5,6,7 bring three duplicate ACKs
#    (fast retransmit); the 8th is lost with only one segment after it (RTO).
Start-Sleep -Seconds 2
$c = New-Object System.Net.Sockets.TcpClient; $c.NoDelay = $true; $c.Connect($Board, 7)
$lport = ([Net.IPEndPoint]$c.Client.LocalEndPoint).Port
[void](Send-Ctrl "drop 4 0")
try { $ok = Invoke-Echo $c (New-Data 12000) } finally { [void](Send-Ctrl "drop 0 0") }
$t2 = Get-Trace 14
$c.Close(); Start-Sleep -Milliseconds 500
Set-Content -Path (Join-Path $OutDir "trace_loss.txt") -Value $t2
Write-Host "2. loss (echo ok=$ok, our port $lport):`n$t2"

# 3. The SYN-ACK is lost: the board drops everything it sends that consumes
#    sequence space until we say stop, 1.5 s later.
Start-Sleep -Seconds 2
[void](Send-Ctrl "drop 1 0")
$c = New-Object System.Net.Sockets.TcpClient; $c.NoDelay = $true
$t = $c.ConnectAsync($Board, 7); Start-Sleep -Milliseconds 1500
[void](Send-Ctrl "drop 0 0")
$connected = $t.Wait(10000)
$lport = ([Net.IPEndPoint]$c.Client.LocalEndPoint).Port
Start-Sleep -Milliseconds 300
$t3 = Get-Trace 12
$c.Close(); Start-Sleep -Milliseconds 300
Set-Content -Path (Join-Path $OutDir "trace_synack_loss.txt") -Value $t3
Write-Host "3. SYN-ACK loss (connected=$connected, our port $lport):`n$t3"
