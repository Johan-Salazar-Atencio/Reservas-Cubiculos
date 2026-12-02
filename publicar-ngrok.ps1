# Publica la página de reservas en internet con ngrok: tus compañeros entran desde casa y la maqueta (ESP32)
# se conecta desde cualquier WiFi. Una sola dirección sirve la página y la API (Vite reenvía /api al backend).
#
# Antes, una sola vez:
#   1. Cuenta gratis en ngrok.com (el dominio fijo gratis sale en el panel, en "Domains").
#   2. ngrok config add-authtoken <TU_AUTHTOKEN>      (el token NO se guarda en este repositorio)
#
# Uso:  powershell -ExecutionPolicy Bypass -File publicar-ngrok.ps1 [-Dominio tu-dominio.ngrok-free.dev]
#       Sin -Dominio, ngrok usa el dominio fijo gratis de tu cuenta (sale en la línea "Forwarding").
# Página:            https://tu-dominio.ngrok-free.dev
# ESP32 (secrets.h): #define SERVIDOR "https://tu-dominio.ngrok-free.dev"
param(
    [string]$Dominio = "",
    [string]$Java21 = "C:\Program Files\Java\jdk-21.0.13.0.3"
)

$ErrorActionPreference = "Stop"
$raiz = $PSScriptRoot
$Dominio = $Dominio -replace '^https?://', '' -replace '/$', ''

$ngrok = (Get-Command ngrok -ErrorAction SilentlyContinue).Source
if (-not $ngrok) {
    $ngrok = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Ngrok*\ngrok.exe" -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
}
if (-not $ngrok) { throw "No encuentro ngrok. Instálalo con: winget install Ngrok.Ngrok" }

function Esperar-Puerto([int]$puerto, [string]$nombre) {
    Write-Host -NoNewline "Esperando a $nombre"
    for ($i = 0; $i -lt 150; $i++) {
        if (Get-NetTCPConnection -LocalPort $puerto -State Listen -ErrorAction SilentlyContinue) { Write-Host " listo."; return }
        Start-Sleep -Seconds 2
        Write-Host -NoNewline "."
    }
    Write-Host ""
    throw "$nombre no arrancó en el puerto $puerto. Revisa su ventana."
}

# 1) Backend (Spring Boot, perfil dev, Java 21) en el puerto 8095
if (Get-NetTCPConnection -LocalPort 8095 -State Listen -ErrorAction SilentlyContinue) {
    Write-Host "El backend ya está corriendo (8095)."
} else {
    Write-Host "Arrancando el backend en otra ventana..."
    $cmd = "`$env:JAVA_HOME = '$Java21'; Set-Location '$raiz\backend'; .\mvnw.cmd spring-boot:run '-Dspring-boot.run.profiles=dev'"
    Start-Process powershell -ArgumentList "-NoExit", "-Command", $cmd
    Esperar-Puerto 8095 "el backend"
}

# 2) Página (Vite) en el puerto 5195; reenvía /api al backend
if (Get-NetTCPConnection -LocalPort 5195 -State Listen -ErrorAction SilentlyContinue) {
    Write-Host "La página ya está corriendo (5195). Si la abriste tú con 'npm run dev', ciérrala y vuelve a usar este script."
} else {
    Write-Host "Arrancando la página en otra ventana..."
    $instalar = if (Test-Path "$raiz\frontend\node_modules") { "" } else { "npm install; " }
    # 127.0.0.1 a propósito: por defecto Vite escucha solo en IPv6 (::1) y ngrok se conecta por IPv4.
    $cmd = "Set-Location '$raiz\frontend'; ${instalar}npm run dev -- --host 127.0.0.1"
    Start-Process powershell -ArgumentList "-NoExit", "-Command", $cmd
    Esperar-Puerto 5195 "la página"
}

# 3) Túnel: la dirección pública apunta a la página (y por ella a la API)
Write-Host ""
if ($Dominio) {
    Write-Host "Página para tus compañeros:  https://$Dominio"
    Write-Host "Maqueta (secrets.h):         #define SERVIDOR `"https://$Dominio`""
} else {
    Write-Host "Tu dirección pública es la de la línea 'Forwarding' (https://....ngrok-free.dev)."
    Write-Host "Compártela con tus compañeros y úsala en secrets.h como SERVIDOR (sin barra al final)."
}
Write-Host "Ctrl+C cierra el túnel (el backend y la página siguen en sus ventanas)."
Write-Host ""
if ($Dominio) {
    & $ngrok http 127.0.0.1:5195 --url "https://$Dominio"
} else {
    & $ngrok http 127.0.0.1:5195
}
