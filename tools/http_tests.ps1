# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Ashish kumar Verma
param(
    [string]$Board = "169.254.100.50",
    [string]$Only = ""
)
# Tier 2.6 of doc/TEST_PLAN.md: the HTTP status page, judged by clients the
# board does not control.
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.Net.Http
[Net.ServicePointManager]::Expect100Continue = $false

function Send-Ctrl([string]$cmd) {
    $u = New-Object System.Net.Sockets.UdpClient; $u.Client.ReceiveTimeout = 1500
    $b = [Text.Encoding]::ASCII.GetBytes($cmd); [void]$u.Send($b, $b.Length, $Board, 9)
    $ep = New-Object System.Net.IPEndPoint([Net.IPAddress]::Any, 0)
    try { $r = $u.Receive([ref]$ep); $s = [Text.Encoding]::ASCII.GetString($r).TrimEnd() } catch { $s = "<no reply>" }
    $u.Close(); return $s
}
function Get-Page([string]$path = "/") {
    # A fresh client per request, so each is one connection, as a browser tab would be.
    $h = New-Object System.Net.Http.HttpClient
    $h.Timeout = [TimeSpan]::FromSeconds(8)
    try {
        $r = $h.GetAsync("http://$Board$path").Result
        $body = $r.Content.ReadAsStringAsync().Result
        $ct = ""; if ($r.Content.Headers.ContentType) { $ct = $r.Content.Headers.ContentType.ToString() }
        return @{ code = [int]$r.StatusCode; type = $ct; body = $body }
    } finally { $h.Dispose() }
}

function Test-H1 {
    Write-Host "== H1 GET /"
    $r = Get-Page "/"
    $hasUp = $r.body -match "Uptime"; $hasTcp = $r.body -match "Segments received"; $hasMac = $r.body -match "Frames received"
    Write-Host ("  status={0} type='{1}' length={2} uptime={3} tcp={4} mac={5}" -f $r.code, $r.type, $r.body.Length, $hasUp, $hasTcp, $hasMac)
    if ($r.code -ne 200 -or $r.type -notmatch "text/html" -or -not ($hasUp -and $hasTcp -and $hasMac)) { throw "H1 FAIL" }
    Write-Host "  H1 PASS"
}
function Test-H2 {
    Write-Host "== H2 100 sequential GET /"
    $ok = 0; $sw = [Diagnostics.Stopwatch]::StartNew()
    for ($i = 0; $i -lt 100; $i++) { $r = Get-Page "/"; if ($r.code -eq 200 -and $r.body -match "</html>") { $ok++ } }
    $sw.Stop()
    Start-Sleep -Milliseconds 800
    $i0 = Send-Ctrl "info 0"; $i1 = Send-Ctrl "info 1"
    Write-Host ("  {0} of 100 OK in {1} ms; blocks: [{2}] [{3}]" -f $ok, $sw.ElapsedMilliseconds, ($i0 -replace ' .*',''), ($i1 -replace ' .*',''))
    if ($ok -ne 100) { throw "H2 FAIL: $ok of 100" }
    foreach ($s in @($i0, $i1)) { if ($s -notmatch '^st=(0|10)\b') { throw "H2 FAIL: a block is stuck: $s" } }
    Write-Host "  H2 PASS"
}
function Test-H3 {
    Write-Host "== H3 8 requests at once"
    $clients = @(); $tasks = @()
    for ($i = 0; $i -lt 8; $i++) {
        $h = New-Object System.Net.Http.HttpClient; $h.Timeout = [TimeSpan]::FromSeconds(5)
        $clients += $h; $tasks += $h.GetAsync("http://$Board/")
    }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    [void][Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]$tasks, 6000)
    $sw.Stop()
    $ok = 0; $refused = 0; $hung = 0
    foreach ($t in $tasks) {
        if ($t.Status -eq "RanToCompletion") { if ([int]$t.Result.StatusCode -eq 200) { $ok++ } }
        elseif ($t.IsFaulted) { $refused++ }
        else { $hung++ }
    }
    foreach ($h in $clients) { $h.Dispose() }
    Write-Host ("  {0} ms: 200={1} refused/failed={2} unresolved={3}" -f $sw.ElapsedMilliseconds, $ok, $refused, $hung)
    Start-Sleep -Milliseconds 500
    $r = Get-Page "/"
    Write-Host ("  afterwards: status={0}" -f $r.code)
    if ($hung -ne 0 -or $ok -lt 1 -or $r.code -ne 200) { throw "H3 FAIL" }
    Write-Host "  H3 PASS"
}
function Test-H4 {
    Write-Host "== H4 GET /nothing"
    $r = Get-Page "/nothing"
    Write-Host ("  status={0} body='{1}'" -f $r.code, $r.body.Trim())
    if ($r.code -ne 404) { throw "H4 FAIL" }
    Write-Host "  H4 PASS"
}
function Test-H5 {
    Write-Host "== H5 silence, then garbage"
    $c = New-Object System.Net.Sockets.TcpClient; $c.Connect($Board, 80); $c.ReceiveTimeout = 6000
    $st = $c.GetStream(); $buf = New-Object byte[] 256
    $sw = [Diagnostics.Stopwatch]::StartNew()
    try { $n = $st.Read($buf, 0, 256) } catch { $n = -1 }
    $sw.Stop()
    $line = if ($n -gt 0) { [Text.Encoding]::ASCII.GetString($buf, 0, $n).Split("`n")[0].Trim() } else { "<nothing>" }
    Write-Host ("  after {0} ms of silence: '{1}'" -f $sw.ElapsedMilliseconds, $line)
    $c.Close()
    $c2 = New-Object System.Net.Sockets.TcpClient; $c2.Connect($Board, 80); $c2.ReceiveTimeout = 4000
    $st2 = $c2.GetStream(); $g = [Text.Encoding]::ASCII.GetBytes("XYZZY no request here`r`n`r`n"); $st2.Write($g, 0, $g.Length)
    try { $n2 = $st2.Read($buf, 0, 256) } catch { $n2 = -1 }
    $line2 = if ($n2 -gt 0) { [Text.Encoding]::ASCII.GetString($buf, 0, $n2).Split("`n")[0].Trim() } else { "<nothing>" }
    Write-Host ("  garbage request: '{0}'" -f $line2)
    $c2.Close()
    Start-Sleep -Milliseconds 800
    $i0 = Send-Ctrl "info 0"; $i1 = Send-Ctrl "info 1"
    Write-Host ("  blocks: [{0}] [{1}]" -f ($i0 -replace ' .*',''), ($i1 -replace ' .*',''))
    if ($line -notmatch "HTTP/1.0 408") { throw "H5 FAIL: no 408" }
    if ($line2 -notmatch "HTTP/1.0 400") { throw "H5 FAIL: no 400" }
    foreach ($s in @($i0, $i1)) { if ($s -match '^st=4\b') { throw "H5 FAIL: a block is still ESTABLISHED" } }
    Write-Host "  H5 PASS"
}
function Test-H6-Counters {
    # The browser half of H6 is a screenshot; this half checks the page's
    # numbers against the UDP stats at the same moment.
    Write-Host "== H6 page counters agree with the control port"
    $r = Get-Page "/stats"
    $s = Send-Ctrl "stats"
    $pageAcc = [int]([regex]::Match($r.body, 'acc=(\d+)').Groups[1].Value)
    $udpAcc = [int]([regex]::Match($s, 'acc=(\d+)').Groups[1].Value)
    Write-Host ("  page acc={0}  udp acc={1}" -f $pageAcc, $udpAcc)
    if ($udpAcc -lt $pageAcc -or $udpAcc -gt ($pageAcc + 1)) { throw "H6 FAIL: counters disagree" }
    Write-Host "  H6 (counters) PASS"
}

switch ($Only) {
    "H1" { Test-H1 } "H2" { Test-H2 } "H3" { Test-H3 } "H4" { Test-H4 } "H5" { Test-H5 } "H6" { Test-H6-Counters }
    default { Test-H1; Test-H4; Test-H2; Test-H3; Test-H5; Test-H6-Counters }
}
