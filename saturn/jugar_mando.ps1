# Lanza el port en Mednafen con un mando XInput (Xbox o compatible) como 3D Control Pad de
# Saturn, en modo analógico, en el puerto 1. No toca mednafen.cfg: todo va por línea de comandos.
#
#   powershell -ExecutionPolicy Bypass -File saturn\jugar_mando.ps1 [-Id 0x...] [-InvertirY]
#
# Mando XInput -> 3D Control Pad -> N64:
#   stick izquierdo     -> stick analógico           -> stick
#   A                   -> B                         -> A (saltar)
#   X                   -> A                         -> B (puñetazo)
#   B                   -> C                         -> A
#   stick derecho/cruceta -> cruceta                 -> botones C
#   Y / LB / RB         -> Y / X / Z                 -> C arriba / C izquierda / C derecha
#   LT / RT             -> gatillos L / R            -> Z / R
#   Start               -> Start                     -> Start
param(
    [string]$Id,        # ID de Mednafen del mando; sin él se busca el primer mando XInput
    [switch]$InvertirY  # si el stick va al revés arriba/abajo
)
$ErrorActionPreference = 'Stop'
$bin = Join-Path $PSScriptRoot '..\emu\local\bin' | Resolve-Path
$cue = Join-Path $PSScriptRoot 'sm64sat.cue' | Resolve-Path
$exe = Join-Path $bin 'mednafen.exe'

Get-Process mednafen -ErrorAction SilentlyContinue | Stop-Process -Force
Start-Sleep -Milliseconds 300

if (-not $Id) {
    # Mednafen lista los mandos al arrancar ("ID: 0x... - XInput Gamepad") en stdout.txt. Un
    # arranque sin juego basta; se queda esperando tras el error, así que se cierra al leerlo.
    $log = Join-Path $bin 'stdout.txt'
    $probe = Start-Process -FilePath $exe -ArgumentList '"__sondeo_mandos__.cue"' -WorkingDirectory $bin `
        -WindowStyle Hidden -PassThru
    $text = ''
    for ($i = 0; $i -lt 50 -and $text -notmatch 'Loading "'; $i++) {
        Start-Sleep -Milliseconds 100
        $text = Get-Content $log -Raw -ErrorAction SilentlyContinue
    }
    if (-not $probe.HasExited) { $probe.Kill() }
    $pads = [regex]::Matches("$text", 'ID: (0x[0-9a-fA-F]+) - (.+)')
    $pick = $pads | Where-Object { $_.Groups[2].Value -match 'XInput' } | Select-Object -First 1
    if (-not $pick) { $pick = $pads | Select-Object -First 1 }
    if (-not $pick) {
        Write-Host 'No se encontró ningún mando: conéctalo y vuelve a lanzar.'
        exit 1
    }
    $Id = $pick.Groups[1].Value
    Write-Host "Mando: $($pick.Groups[2].Value.Trim()) ($Id)"
}

# XInput en Mednafen: botones = bits de wButtons (0 arriba, 1 abajo, 2 izquierda, 3 derecha,
# 4 Start, 5 Back, 6/7 sticks, 8 LB, 9 RB, 12 A, 13 B, 14 X, 15 Y); ejes 0/1 stick izquierdo,
# 2/3 derecho (Y positivo hacia arriba, como en XInput: comprobado con el mando), 4/5 gatillos.
$j = "joystick $Id"
$up = if ($InvertirY) { 'abs_1-' } else { 'abs_1+' }
$down = if ($InvertirY) { 'abs_1+' } else { 'abs_1-' }
$cUp = if ($InvertirY) { 'abs_3-' } else { 'abs_3+' }
$cDown = if ($InvertirY) { 'abs_3+' } else { 'abs_3-' }
$map = [ordered]@{
    'ss.input.port1'                 = '3dpad'
    'ss.input.port1.3dpad.mode.defpos' = 'analog'
    'ss.input.port1.3dpad.analog_left'  = "$j abs_0-"
    'ss.input.port1.3dpad.analog_right' = "$j abs_0+"
    'ss.input.port1.3dpad.analog_up'    = "$j $up"
    'ss.input.port1.3dpad.analog_down'  = "$j $down"
    'ss.input.port1.3dpad.up'    = "$j button_0 || $j $cUp"
    'ss.input.port1.3dpad.down'  = "$j button_1 || $j $cDown"
    'ss.input.port1.3dpad.left'  = "$j button_2 || $j abs_2-"
    'ss.input.port1.3dpad.right' = "$j button_3 || $j abs_2+"
    'ss.input.port1.3dpad.start' = "$j button_4"
    'ss.input.port1.3dpad.b'     = "$j button_12"
    'ss.input.port1.3dpad.c'     = "$j button_13"
    'ss.input.port1.3dpad.a'     = "$j button_14"
    'ss.input.port1.3dpad.y'     = "$j button_15"
    'ss.input.port1.3dpad.x'     = "$j button_8"
    'ss.input.port1.3dpad.z'     = "$j button_9"
    'ss.input.port1.3dpad.ls'    = "$j abs_4+"
    'ss.input.port1.3dpad.rs'    = "$j abs_5+"
}
$argv = @('-ss.cart', 'extram4')
foreach ($k in $map.Keys) { $argv += "-$k"; $argv += "`"$($map[$k])`"" }
$argv += "`"$cue`""
Start-Process -FilePath $exe -ArgumentList $argv -WorkingDirectory $bin
Write-Host 'Lanzado. Si el stick va al revés arriba/abajo, vuelve a lanzar con -InvertirY.'
