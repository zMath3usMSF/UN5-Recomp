# Copia de out\recomp_stage apenas os arquivos que mudaram, para o Visual Studio
# recompilar so o necessario. Os .cpp vao para ps2xRuntime\src\runner e os
# headers gerados (.h) vao para ps2xRuntime\include, que e onde o build os procura.
# O ps2_recomp nao apaga arquivos antigos da pasta de saida, entao so conta como
# "atual" o que foi gravado na ultima geracao; funcoes que sumiram ou mudaram de
# nome viram arquivos vazios no runner (senao entram na build e duplicam codigo).
param(
    [string]$Stage   = "$PSScriptRoot\out\recomp_stage",
    [string]$Runner  = "$PSScriptRoot\ps2xRuntime\src\runner",
    [string]$Include = "$PSScriptRoot\ps2xRuntime\include"
)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path $Stage)) { Write-Error "Pasta de saida nao encontrada: $Stage" }

$header = Join-Path $Stage 'ps2_recompiled_functions.h'
$cutoff = (Get-Item $header).LastWriteTime.AddMinutes(-30)

$copied = 0; $same = 0; $old = 0
$current = @{}
Get-ChildItem -Path $Stage -File -Recurse | ForEach-Object {
    if ($_.LastWriteTime -lt $cutoff) { $old++; return }
    $rel = $_.FullName.Substring($Stage.Length).TrimStart('\')
    $current[$rel.ToLower()] = $true
    $targetDir = if ($_.Extension -eq '.h') { $Include } else { $Runner }
    $dest = Join-Path $targetDir $rel
    $changed = $true
    if (Test-Path $dest) {
        $d = Get-Item $dest
        if ($d.Length -eq $_.Length) {
            $changed = (Get-FileHash $_.FullName -Algorithm MD5).Hash -ne (Get-FileHash $dest -Algorithm MD5).Hash
        }
    }
    if ($changed) {
        New-Item -ItemType Directory -Force -Path (Split-Path $dest) | Out-Null
        Copy-Item $_.FullName $dest -Force
        Write-Host "atualizado: $dest"
        $copied++
    } else { $same++ }
}

# Arquivos de funcao gerados (nome_0xENDERECO.cpp) que nao sairam nesta geracao.
$emptied = 0
Get-ChildItem -Path $Runner -File -Filter '*.cpp' | Where-Object {
    $_.Name -match '_0x[0-9a-fA-F]+\.cpp$' -and -not $current.ContainsKey($_.Name.ToLower()) -and $_.Length -gt 200
} | ForEach-Object {
    Set-Content -Path $_.FullName -Value '// obsoleto: esta funcao nao existe mais na geracao atual'
    Write-Host "esvaziado (obsoleto): $($_.FullName)"
    $emptied++
}

Write-Host ""
Write-Host "Atualizados: $copied  |  iguais: $same  |  ignorados (geracao antiga): $old  |  esvaziados: $emptied"
