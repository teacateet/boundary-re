# run_mock_test.ps1 -- one-shot "mock mode" joint test.
#
#   start local metaserver (Node)
#   -> seed the DS pool + keep-alive heartbeat (pool TTL is 60s; the smoke takes ~90s)
#   -> run the recompiled client's ONLINE smoke (-world -lp -online -LogicServerURL=...)
#   -> parse the run's own PBRecompSmoke-<uuid>.txt report
#   -> stop server / keep-alive -> print verdict
#
# Prerequisites:
#   - UE 4.27.2 installed (UE427_ROOT or default Epic Games location)
#   - a ProjectBoundary UE project with Content (default C:\UEProjects\ProjectBoundary,
#     override with -Project or PB_UE_PROJECT) whose Source has the online stack applied
#     (run mock\apply_client_mods.ps1 once)
#   - node on PATH (>= 22.13 / 24), metaserver deps installed (npm ci --prefix metaserver --omit=dev)
#   - python on PATH (only used by apply_client_mods.ps1; this script does not need it)
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File mock\run_mock_test.ps1
#   powershell -NoProfile -ExecutionPolicy Bypass -File mock\run_mock_test.ps1 -Project C:\UEProjects\ProjectBoundary -KeepServer
param(
  [string]$Project = '',
  [string]$EngineRoot = '',
  [int]$Capacity = 8,
  [ValidateRange(1, 65535)][int]$HttpPort = 8000,
  [int]$KeepAliveSec = 8,
  [int]$TimeoutSec = 600,
  [switch]$KeepServer
)

$ErrorActionPreference = 'Stop'
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path

if (-not $Project) {
  if ($env:PB_UE_PROJECT) { $Project = $env:PB_UE_PROJECT }
  else { $Project = 'C:\UEProjects\ProjectBoundary' }
}
if (-not $EngineRoot) {
  if ($env:UE427_ROOT) { $EngineRoot = $env:UE427_ROOT }
  elseif (Test-Path (Join-Path $env:ProgramFiles 'Epic Games\UE_4.27')) { $EngineRoot = Join-Path $env:ProgramFiles 'Epic Games\UE_4.27' }
  else { $EngineRoot = Join-Path $env:USERPROFILE 'Epic Games\UE_4.27' }
}

$uproject = Join-Path $Project 'ProjectBoundary.uproject'
$editor   = Join-Path $EngineRoot 'Engine\Binaries\Win64\UE4Editor-Cmd.exe'
$onlineH  = Join-Path $Project 'Source\ProjectBoundary\PBOnlineStack.h'
$runDir   = Join-Path $PSScriptRoot '.run'

# --- preflight ---------------------------------------------------------------
if (-not (Test-Path $uproject)) { Write-Host ('[FAIL] uproject not found: ' + $uproject); exit 2 }
if (-not (Test-Path $editor))   { Write-Host ('[FAIL] UE4Editor-Cmd not found: ' + $editor + ' (set UE427_ROOT)'); exit 2 }
if (-not (Test-Path $onlineH))  { Write-Host ('[FAIL] PBOnlineStack.h not found in ' + $Project + '\Source\ProjectBoundary -- run mock\apply_client_mods.ps1 first'); exit 2 }
if (-not (Get-Command node -ErrorAction SilentlyContinue)) { Write-Host '[FAIL] node not found on PATH'; exit 2 }

$busy = $false
try { $c = New-Object System.Net.Sockets.TcpClient; $c.Connect('127.0.0.1', $HttpPort); $busy = $true; $c.Close() } catch { }
if ($busy) { Write-Host ('[FAIL] port ' + $HttpPort + ' is already in use (another metaserver running?)'); exit 2 }

New-Item -ItemType Directory -Force -Path $runDir | Out-Null
$stamp  = Get-Date -Format 'yyyyMMdd_HHmmss'
$msLog  = Join-Path $runDir ('metaserver_' + $stamp + '.log')
$msErr  = Join-Path $runDir ('metaserver_' + $stamp + '.err.log')
$outLog = Join-Path $runDir ('online_smoke_' + $stamp + '.out.log')
$errLog = Join-Path $runDir ('online_smoke_' + $stamp + '.err.log')

$ms = $null
$ka = $null
$ep = $null
$exitCode = 1
$previousPort = $env:PORT
$previousPublicHttpPort = $env:BOUNDARY_PUBLIC_HTTP_PORT
$previousRpcPort = $env:RPC_PORT
$previousMatchmakingPort = $env:MATCHMAKING_PORT
$previousBindHost = $env:BOUNDARY_BIND_HOST
$previousPublicHost = $env:BOUNDARY_PUBLIC_HOST
try {
  # --- 1) start metaserver (localhost only) ---------------------------------
  $env:BOUNDARY_BIND_HOST   = '127.0.0.1'
  $env:BOUNDARY_PUBLIC_HOST = '127.0.0.1'
  $env:PORT = [string]$HttpPort
  $env:BOUNDARY_PUBLIC_HTTP_PORT = [string]$HttpPort
  $env:RPC_PORT = '6969'
  $env:MATCHMAKING_PORT = '9000'
  Write-Host ('[run] starting metaserver (127.0.0.1:' + $HttpPort + ' / 6969 / 9000) ...')
  $ms = Start-Process -FilePath 'node' -ArgumentList @('metaserver/index.js') -WorkingDirectory $RepoRoot `
        -RedirectStandardOutput $msLog -RedirectStandardError $msErr -PassThru -WindowStyle Hidden

  $deadline = (Get-Date).AddSeconds(40)
  $ready = $false
  while ((Get-Date) -lt $deadline) {
    try {
      $r = Invoke-WebRequest -Uri ('http://127.0.0.1:' + $HttpPort + '/') -TimeoutSec 2 -UseBasicParsing
      if ($r.StatusCode -eq 200) { $ready = $true; break }
    } catch { }
    Start-Sleep -Milliseconds 500
  }
  if (-not $ready) { Write-Host '[FAIL] metaserver did not become ready within 40s (see ' + $msLog + ')'; throw 'server-not-ready' }

  # --- 2) seed DS pool + keep-alive -----------------------------------------
  $seed = Invoke-RestMethod -Uri ('http://127.0.0.1:' + $HttpPort + '/api/ds/pool/self') -Method Post `
            -Body ('{"capacity":' + $Capacity + '}') -ContentType 'application/json' -TimeoutSec 5
  $dsId = [string]$seed.id
  Write-Host ('[ok] DS pool seeded: id=' + $dsId + ' capacity=' + $Capacity + ' (heartbeat every ' + $KeepAliveSec + 's)')
  $ka = Start-Process -FilePath 'powershell.exe' `
          -ArgumentList @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-WindowStyle', 'Hidden', '-File', (Join-Path $PSScriptRoot 'ds_keepalive.ps1'), '-Meta', ('http://127.0.0.1:' + $HttpPort), '-Id', $dsId, '-IntervalSec', $KeepAliveSec) `
          -PassThru -WindowStyle Hidden

  # --- 3) run the ONLINE smoke ---------------------------------------------
  $runId = [guid]::NewGuid().ToString('N')
  $editorArgs = @(
    ('"' + $uproject + '"'),
    '-run=PBRecompSmoke',
    ('-SmokeRunId=' + $runId),
    '-world', '-lp', '-online',
    ('-LogicServerURL=http://127.0.0.1:' + $HttpPort),
    '-stdout', '-unattended', '-nosplash', '-log'
  )
  Write-Host ('[run] online smoke: UE4Editor-Cmd ... -SmokeRunId=' + $runId + ' (may take ~1-2 min)')
  $ep = Start-Process -FilePath $editor -ArgumentList $editorArgs -PassThru -WindowStyle Hidden `
          -RedirectStandardOutput $outLog -RedirectStandardError $errLog
  $finished = $ep.WaitForExit($TimeoutSec * 1000)
  if (-not $finished) {
    Write-Host ('[FAIL] editor did not finish within ' + $TimeoutSec + 's; killing it')
    try { $ep.Kill() } catch { }
  }

  # --- 4) parse this run's own report --------------------------------------
  $report = Join-Path $Project ('Saved\PBRecompSmoke-' + $runId + '.txt')
  if (-not (Test-Path $report)) {
    Write-Host ('[FAIL] no report for run ' + $runId + ': ' + $report)
    Write-Host ('       editor exit code: ' + $ep.ExitCode)
  } else {
    $text  = [System.IO.File]::ReadAllText($report)
    $lines = $text -split "`r?`n"
    $online = @($lines | Where-Object { $_ -match '^ONLINE chain ' } | Select-Object -Last 1)
    $result = @($lines | Where-Object { $_ -match '^RESULT:' } | Select-Object -Last 1)
    $onlineOk = ($online.Count -eq 1) -and ($online[0] -match '^ONLINE chain http-login=1 handshake=1 batch=1\(count \d+\) heartbeats=\d+ matchmaking-trio=1 \(want all 1\)$')
    $resultOk = ($result.Count -eq 1) -and ($result[0] -eq 'RESULT: 0 fail(s)')
    $beginPlay = ($lines -contains 'WORLD BeginPlay done')
    $gesOk = ($lines -contains 'WORLD GES event-chain OK broadcasts=5 deliveries=2 payload-checks=2')
    $lpOk = [bool]($lines | Where-Object { $_ -match '^WORLD LP slate-create-attempt=\d+ slate=\d+ lp-create=1 setplayer=1 ' } | Select-Object -First 1)

    Write-Host ''
    Write-Host '--- smoke report (key lines) ---'
    if ($online.Count -eq 1) { Write-Host $online[0] } else { Write-Host '[missing ONLINE chain line]' }
    if ($result.Count -eq 1) { Write-Host $result[0] } else { Write-Host '[missing RESULT line]' }
    Write-Host ('WORLD BeginPlay done: ' + $beginPlay + ' | GES event-chain OK: ' + $gesOk + ' | LP create/setplayer: ' + $lpOk)
    Write-Host ('report: ' + $report)
    $ecVal = $ep.ExitCode
    if ($null -eq $ecVal) { $ecVal = 'n/a' }
    Write-Host ('editor exit code: ' + $ecVal + '  (exit=1 is the known Content malformed-tag baseline; the report RESULT line is authoritative)')

    if ($onlineOk -and $resultOk) {
      Write-Host ''
      Write-Host '=== MOCK ONLINE CHAIN: PASS ==='
      $exitCode = 0
    } else {
      Write-Host ''
      Write-Host ('=== MOCK ONLINE CHAIN: FAIL (onlineOk=' + $onlineOk + ' resultOk=' + $resultOk + ' beginPlay=' + $beginPlay + ' ges=' + $gesOk + ' lp=' + $lpOk + ') ===')
    }
  }

  # --- 5) metaserver-side evidence -----------------------------------------
  Write-Host ''
  Write-Host '--- metaserver evidence ---'
  if (Test-Path $msLog) {
    $ev = Get-Content $msLog -ErrorAction SilentlyContinue | Where-Object { $_ -match 'Client connected|Start Matchmaking|status=found|status=queued|\[MATCH\] Query|\[MATCH\] Stop|\[MATCH\] ticket=' } | Select-Object -Last 10
    if ($ev) { $ev | ForEach-Object { Write-Host ('  ' + $_) } } else { Write-Host '  (no matchmaking lines found in ' + $msLog + ')' }
  }
  Write-Host ('metaserver log: ' + $msLog)
  Write-Host ('editor stdout: ' + $outLog)
}
catch {
  if ($_.Exception.Message -ne 'server-not-ready') { Write-Host ('[ERROR] ' + $_.Exception.Message) }
  $exitCode = 1
}
finally {
  $env:PORT = $previousPort
  $env:BOUNDARY_PUBLIC_HTTP_PORT = $previousPublicHttpPort
  $env:RPC_PORT = $previousRpcPort
  $env:MATCHMAKING_PORT = $previousMatchmakingPort
  $env:BOUNDARY_BIND_HOST = $previousBindHost
  $env:BOUNDARY_PUBLIC_HOST = $previousPublicHost
  if ($ka -and -not $ka.HasExited) { try { Stop-Process -Id $ka.Id -Force -ErrorAction SilentlyContinue } catch { } }
  if ($KeepServer) {
    if ($ms -and -not $ms.HasExited) { Write-Host ('[keep] metaserver left running, PID ' + $ms.Id + ' (http://127.0.0.1:' + $HttpPort + ')') }
  } else {
    if ($ms -and -not $ms.HasExited) { try { Stop-Process -Id $ms.Id -Force -ErrorAction SilentlyContinue } catch { } }
  }
  if ($ep -and -not $ep.HasExited) { try { Stop-Process -Id $ep.Id -Force -ErrorAction SilentlyContinue } catch { } }
}

exit $exitCode
