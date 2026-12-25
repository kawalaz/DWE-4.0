param(
    [string]$Loadgen = ".\build\Release\dwe_replication_loadgen.exe",
    [int[]]$ClientCounts = @(128, 500, 2000),
    [int]$Entities = 256,
    [int]$Ticks = 10,
    [int]$Timeout = 30
)
$ErrorActionPreference = "Stop"
if (!(Test-Path $Loadgen)) { throw "DWRP loadgen executable not found: $Loadgen" }

foreach ($count in $ClientCounts) {
    Write-Host ""
    Write-Host "=== Real UDP DWRP replication: $count clients, $Entities entities ==="
    & $Loadgen --clients $count --entities $Entities --ticks $Ticks --timeout $Timeout
    if ($LASTEXITCODE -ne 0) {
        throw "DWRP UDP benchmark failed at $count clients (exit $LASTEXITCODE)"
    }
}
