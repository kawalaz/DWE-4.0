param([string]$Server = ".\build\Release\dwe_server.exe",[string]$Loadgen = ".\build\Release\dwe_loadgen.exe",[int]$Port = 27015,[int]$Duration = 20,[int]$Threads = 8)
$ErrorActionPreference = "Stop"
if (!(Test-Path $Server)) { throw "Server executable not found: $Server" }
if (!(Test-Path $Loadgen)) { throw "Loadgen executable not found: $Loadgen" }
$log = Join-Path $PWD "udp-replication-server.log"
$proc = Start-Process -FilePath $Server -ArgumentList @("$Port","2200","--no-echo","--stats-interval","5") -PassThru -RedirectStandardOutput $log -RedirectStandardError "$log.err"
try {
 Start-Sleep -Seconds 2
 foreach ($n in @(128,500,2000)) {
  Write-Host "Real UDP sessions: $n clients"
  & $Loadgen --mode udp --host 127.0.0.1 --port $Port --clients $n --duration $Duration --drain 10 --threads $Threads --ramp-rate 1000
  if ($LASTEXITCODE -ne 0) { throw "UDP load test failed at $n clients (exit $LASTEXITCODE)" }
  Start-Sleep -Seconds 2
 }
} finally {
 if (!$proc.HasExited) { Stop-Process -Id $proc.Id -Force }
 Write-Host "Server stats: $log"
}
