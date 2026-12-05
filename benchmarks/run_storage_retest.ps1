param(
    [Parameter(Mandatory)][string]$BinaryDirectory,
    [Parameter(Mandatory)][string]$OutputDirectory
)
$ErrorActionPreference = 'Stop'
$bin = (Resolve-Path -LiteralPath $BinaryDirectory).Path
$out = New-Item -ItemType Directory -Force -Path $OutputDirectory
$process = [System.Diagnostics.Process]::GetCurrentProcess()
$previous = $process.ProcessorAffinity
try {
    $process.ProcessorAffinity = [IntPtr]1
    $paths = foreach ($round in 0..5) {
        $order = if ($round % 2 -eq 0) { 'sparse','dense' } else { 'dense','sparse' }
        foreach ($mode in $order) {
            $rows = & (Join-Path $bin 'ekit_access_paths_bench.exe') $round $mode
            if ($LASTEXITCODE -ne 0) { throw "Access paths failed in round $round ($mode)" }
            $rows | Select-Object -Skip 1
        }
    }
    @('run,storage,operation,ms,checksum') + $paths |
        Set-Content -Encoding utf8 -LiteralPath (Join-Path $out.FullName 'access_paths.csv')

    $split = foreach ($round in 0..5) {
        $rows = & (Join-Path $bin 'ekit_random_create_bench.exe') $round
        if ($LASTEXITCODE -ne 0) { throw "Random access/creation failed in round $round" }
        $rows | Select-Object -Skip 1
    }
    @('run,reserved,operation,ms,checksum') + $split |
        Set-Content -Encoding utf8 -LiteralPath (Join-Path $out.FullName 'random_create.csv')
} finally {
    $process.ProcessorAffinity = $previous
}
