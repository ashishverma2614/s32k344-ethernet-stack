# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
param(
    [string]$Board = "169.254.100.50",
    [string]$Only = ""
)
$ErrorActionPreference = "Stop"
$script:Rng = New-Object System.Random(12345)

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
    return $h
}

function New-Data([int]$n) {
    $d = New-Object byte[] $n
    $script:Rng.NextBytes($d)
    return $d
}

function Connect-Board([int]$timeoutMs = 5000) {
    $c = New-Object System.Net.Sockets.TcpClient
    $c.NoDelay = $true
    $c.ReceiveTimeout = 10000
    $c.SendTimeout = 10000
    $t = $c.ConnectAsync($Board, 7)
    if (-not $t.Wait($timeoutMs)) { throw "connect timeout" }
    return $c
}

# Interleaved write/read so the echo pipeline never deadlocks.
function Invoke-Echo([System.Net.Sockets.TcpClient]$c, [byte[]]$data, [int]$chunk = 2048, [int]$readTimeoutMs = 10000) {
    $st = $c.GetStream()
    $got = New-Object byte[] $data.Length
    $w = 0; $r = 0
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $tmp = New-Object byte[] 16384
    while ($r -lt $data.Length) {
        if ($w -lt $data.Length) {
            $n = [Math]::Min($chunk, $data.Length - $w)
            $st.Write($data, $w, $n); $w += $n
        }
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
    $same = [Linq.Enumerable]::SequenceEqual([byte[]]$data, [byte[]]$got)
    return @{ same = $same; ms = $sw.ElapsedMilliseconds; bytes = $data.Length }
}

function Test-B1() {
    Write-Host "== B1 echo sizes"
    $sizes = 1, 2, 3, 100, 512, 1000, 1460, 1461, 2048, 2920, 4096, 4380, 4381, 8191, 8192
    $c = Connect-Board
    foreach ($n in $sizes) {
        $res = Invoke-Echo $c (New-Data $n) 8192
        Write-Host ("  {0,5} bytes  same={1}  {2} ms" -f $n, $res.same, $res.ms)
        if (-not $res.same) { throw "B1 FAIL at $n" }
    }
    $c.Close()
    Write-Host "  B1 PASS"
}

function Test-B2([int]$kb = 256) {
    Write-Host "== B2 bulk $kb KB"
    $s0 = Get-Stats
    $c = Connect-Board
    $res = Invoke-Echo $c (New-Data ($kb * 1024)) 4096
    $c.Close()
    Start-Sleep -Milliseconds 300
    $s1 = Get-Stats
    $kbps = [Math]::Round(($res.bytes * 2 / 1024.0) / ($res.ms / 1000.0), 1)
    Write-Host ("  same={0}  {1} ms  {2} KB/s (both directions)  rtx={3} frtx={4} dupt={5} oooh={6} trim={7} full={8}" -f $res.same, $res.ms, $kbps, ($s1.rtx - $s0.rtx), ($s1.frtx - $s0.frtx), ($s1.dupt - $s0.dupt), ($s1.oooh - $s0.oooh), ($s1.trim - $s0.trim), ($s1.full - $s0.full))
    if (-not $res.same) { throw "B2 FAIL" }
    Write-Host "  B2 PASS"
    return $s1
}

function Test-B3() {
    Write-Host "== B3 board closes first"
    $c = Connect-Board
    $res = Invoke-Echo $c (New-Data 100)
    # Which block is ours? The one whose remote port is our local port.
    $lport = ([Net.IPEndPoint]$c.Client.LocalEndPoint).Port
    $blk = -1
    foreach ($k in 0, 1) { if ((Send-Ctrl "info $k") -match ("st=4 rport=" + $lport + " ")) { $blk = $k } }
    if ($blk -lt 0) { throw "B3: cannot find our block" }
    $reply = Send-Ctrl "close $blk"
    Write-Host "  close $blk -> $reply"
    $st = $c.GetStream()
    $c.ReceiveTimeout = 3000
    $buf = New-Object byte[] 16
    try { $n = $st.Read($buf, 0, 16) } catch { $n = -1 }
    $half = Send-Ctrl "info $blk"
    Write-Host "  Read() returned $n (0 = clean EOF); board while we hold our side open: $half"
    # Our FIN only goes when we close our send side; until then the board
    # must sit in FIN-WAIT-2 (6). Shutdown(Send) makes Windows send a plain
    # FIN. A TcpClient.Close() from CLOSE-WAIT makes Windows put a RST on
    # the wire as well, sometimes one past its FIN and sometimes exactly at
    # RCV.NXT - which a conforming TCP must obey as an abort (RFC 5961).
    $c.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
    Start-Sleep -Milliseconds 300
    $info = Send-Ctrl "info $blk"
    Write-Host "  after our FIN: $info"
    # Now the full close: whatever RSTs Windows adds must be ignored in
    # TIME-WAIT (RFC 1337) and the block must still be there.
    $c.Close()
    Start-Sleep -Milliseconds 300
    $after = Send-Ctrl "info $blk"
    Write-Host "  after our close: $after"
    if ($n -ne 0) { throw "B3 FAIL: no EOF" }
    if ($half -notmatch 'st=6 ') { throw "B3 FAIL: board not in FIN_WAIT_2 (6) during half-close" }
    if ($info -notmatch 'st=10 ') { throw "B3 FAIL: board not in TIME_WAIT (10) after our FIN" }
    if ($after -notmatch 'st=10 ') { throw "B3 FAIL: TIME_WAIT did not survive the host's RSTs" }
    Write-Host "  B3 PASS (TIME_WAIT expiry: tw counter checked after 60 s)"
}

function Test-B4() {
    Write-Host "== B4 board as client"
    $l = New-Object System.Net.Sockets.TcpListener([Net.IPAddress]::Any, 0)
    $l.Start()
    $port = ([Net.IPEndPoint]$l.LocalEndpoint).Port
    $reply = Send-Ctrl "connect $port"
    Write-Host "  connect $port -> $reply"
    $t = $l.AcceptTcpClientAsync()
    if (-not $t.Wait(5000)) { throw "B4 FAIL: no connection from board" }
    $c = $t.Result
    $st = $c.GetStream()
    $c.ReceiveTimeout = 3000
    $buf = New-Object byte[] 64
    $n = $st.Read($buf, 0, 64)
    $hello = [Text.Encoding]::ASCII.GetString($buf, 0, $n)
    Write-Host ("  board said: '{0}'" -f $hello.TrimEnd())
    $msg = [Text.Encoding]::ASCII.GetBytes("ping from host")
    $st.Write($msg, 0, $msg.Length)
    $n = $st.Read($buf, 0, 64)
    $echo = [Text.Encoding]::ASCII.GetString($buf, 0, $n)
    Write-Host ("  board echoed: '{0}'" -f $echo)
    $c.Client.Shutdown([Net.Sockets.SocketShutdown]::Send)
    try { $n = $st.Read($buf, 0, 64) } catch { $n = -1 }
    Write-Host "  after our FIN, Read() returned $n (0 = board closed too)"
    $c.Close(); $l.Stop()
    if ($hello -notmatch 'HELLO FROM S32K344') { throw "B4 FAIL: greeting" }
    if ($echo -ne "ping from host") { throw "B4 FAIL: echo" }
    if ($n -ne 0) { throw "B4 FAIL: no EOF" }
    Write-Host "  B4 PASS"
}

function Test-B5() {
    Write-Host "== B5 two clients at once"
    $a = Connect-Board; $b = Connect-Board
    $da = New-Data 65536; $db = New-Data 65536
    $sa = $a.GetStream(); $sb = $b.GetStream()
    $ga = New-Object byte[] $da.Length; $gb = New-Object byte[] $db.Length
    $wa = 0; $wb = 0; $ra = 0; $rb = 0
    $tmp = New-Object byte[] 16384
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($ra -lt $da.Length -or $rb -lt $db.Length) {
        if ($wa -lt $da.Length) { $n = [Math]::Min(2048, $da.Length - $wa); $sa.Write($da, $wa, $n); $wa += $n }
        if ($wb -lt $db.Length) { $n = [Math]::Min(2048, $db.Length - $wb); $sb.Write($db, $wb, $n); $wb += $n }
        $spun = 0
        while (($sa.DataAvailable -or $sb.DataAvailable -or ($wa -ge $da.Length -and $wb -ge $db.Length)) -and ($ra -lt $da.Length -or $rb -lt $db.Length)) {
            if ($sa.DataAvailable -and $ra -lt $da.Length) { $n = $sa.Read($tmp, 0, [Math]::Min($tmp.Length, $da.Length - $ra)); [Array]::Copy($tmp, 0, $ga, $ra, $n); $ra += $n }
            if ($sb.DataAvailable -and $rb -lt $db.Length) { $n = $sb.Read($tmp, 0, [Math]::Min($tmp.Length, $db.Length - $rb)); [Array]::Copy($tmp, 0, $gb, $rb, $n); $rb += $n }
            if (-not ($sa.DataAvailable -or $sb.DataAvailable)) { Start-Sleep -Milliseconds 2; $spun++; if ($spun -gt 2500) { throw "B5 stall a=$ra b=$rb" } }
        }
        if ($sw.ElapsedMilliseconds -gt 120000) { throw "B5 timeout" }
    }
    $okA = [Linq.Enumerable]::SequenceEqual([byte[]]$da, [byte[]]$ga)
    $okB = [Linq.Enumerable]::SequenceEqual([byte[]]$db, [byte[]]$gb)
    $a.Close(); $b.Close()
    Write-Host ("  A same={0}  B same={1}  {2} ms for 2 x 64 KB" -f $okA, $okB, $sw.ElapsedMilliseconds)
    if (-not ($okA -and $okB)) { throw "B5 FAIL" }
    Write-Host "  B5 PASS"
}

function Test-B7() {
    Write-Host "== B7 SYN flood: 300 connections in about 10 s"
    $s0 = Get-Stats
    # Windows answers a RST to its SYN by re-sending the SYN every 500 ms
    # a few times before it reports "refused" (about 2 s). Each batch of 30
    # gets 2.5 s, so every attempt resolves one way or the other.
    $served = 0; $refused = 0; $other = 0
    $sw = [Diagnostics.Stopwatch]::StartNew()
    for ($b = 0; $b -lt 10; $b++) {
        $batch = @()
        for ($i = 0; $i -lt 30; $i++) {
            $c = New-Object System.Net.Sockets.TcpClient
            $batch += @{ c = $c; t = $c.ConnectAsync($Board, 7) }
        }
        Start-Sleep -Milliseconds 2500
        foreach ($e in $batch) {
            if ($e.t.IsFaulted) { $refused++ }
            elseif ($e.t.IsCompleted) { $served++ }
            else { $other++ }
            $e.c.Close()
        }
    }
    $sw.Stop()
    Start-Sleep -Milliseconds 500
    $s1 = Get-Stats
    Write-Host ("  {0} ms: served={1} refused={2} unresolved={3}; board busy={4} (SYN attempts refused, retries included) acc={5} rsts={6}" -f $sw.ElapsedMilliseconds, $served, $refused, $other, ($s1.busy - $s0.busy), ($s1.acc - $s0.acc), ($s1.rsts - $s0.rsts))
    if ($other -ne 0) { throw "B7 FAIL: $other connections neither served nor refused" }
    # The pool must not be wedged afterwards.
    Start-Sleep -Milliseconds 500
    $c = Connect-Board
    $res = Invoke-Echo $c (New-Data 3000)
    $c.Close()
    Write-Host ("  afterwards: echo 3000 same={0}" -f $res.same)
    if (-not $res.same) { throw "B7 FAIL: pool wedged" }
    # Exhaust the pool for real: hold both blocks, a third must be refused at once.
    Start-Sleep -Milliseconds 500
    $s2 = Get-Stats
    $h1 = Connect-Board; $h2 = Connect-Board
    $c3 = New-Object System.Net.Sockets.TcpClient
    $t3 = $c3.ConnectAsync($Board, 7)
    $refusedFast = $false; $err = ""
    try { if ($t3.Wait(4000)) { $err = "accepted" } else { $err = "no answer in 4 s" } }
    catch { $refusedFast = $true; $err = $_.Exception.InnerException.InnerException.SocketErrorCode }
    $c3.Close()
    $s3 = Get-Stats
    $rA = Invoke-Echo $h1 (New-Data 1000); $rB = Invoke-Echo $h2 (New-Data 1000)
    $h1.Close(); $h2.Close()
    Start-Sleep -Milliseconds 300
    $c4 = Connect-Board; $r4 = Invoke-Echo $c4 (New-Data 1000); $c4.Close()
    Write-Host ("  pool full: third connect -> {0}; board busy={1} rsts={2}; held pair still echo {3}/{4}; after release echo {5}" -f $err, ($s3.busy - $s2.busy), ($s3.rsts - $s2.rsts), $rA.same, $rB.same, $r4.same)
    if (-not $refusedFast) { throw "B7 FAIL: third connection not refused ($err)" }
    if (($s3.busy - $s2.busy) -lt 1) { throw "B7 FAIL: refusal not counted" }
    if (-not ($rA.same -and $rB.same -and $r4.same)) { throw "B7 FAIL: service after refusal" }
    Write-Host "  B7 PASS"
}

function Test-B6-Start() {
    Write-Host "== B6 idle 90 s (opening; data sent after the wait)"
    $c = Connect-Board
    $res = Invoke-Echo $c (New-Data 50)
    return $c
}
function Test-B6-Finish([System.Net.Sockets.TcpClient]$c) {
    $res = Invoke-Echo $c (New-Data 3000)
    $info = Send-Ctrl "info 0"
    Write-Host ("  after idle: echo 3000 same={0}; board: {1}" -f $res.same, $info)
    $c.Close()
    if (-not $res.same) { throw "B6 FAIL" }
    Write-Host "  B6 PASS"
}

if ($Only -eq "") { Write-Host "board=$Board"; Write-Host ("stats: " + (Send-Ctrl "stats")) }
switch ($Only) {
    "B1" { Test-B1 }
    "B2" { [void](Test-B2 256) }
    "B3" { Test-B3 }
    "B4" { Test-B4 }
    "B5" { Test-B5 }
    "B7" { Test-B7 }
    "B6" {
        $c = Test-B6-Start
        for ($k = 0; $k -lt 5; $k++) { Start-Sleep -Seconds 18; Write-Host ("  ...{0} s" -f (($k + 1) * 18)) }
        Test-B6-Finish $c
    }
    "stats" { Write-Host (Send-Ctrl "stats"); Write-Host (Send-Ctrl "info 0"); Write-Host (Send-Ctrl "info 1") }
    default { Test-B1; [void](Test-B2 256); Test-B5; Test-B4; Test-B3; Test-B7 }
}
