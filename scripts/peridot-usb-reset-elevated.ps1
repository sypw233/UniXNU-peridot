$ErrorActionPreference = 'Continue'

$log = Join-Path $env:TEMP 'peridot-usb-reset-elevated.log'
$hubs = @(
    'USB\VID_214B&PID_7250\6&287affc&0&1',
    'USB\VID_05E3&PID_0610\6&109510f2&0&2'
)
$controllers = @(
    'PCI\VEN_1022&DEV_1639&SUBSYS_382817AA&REV_00\4&20C24D55&0&0341',
    'PCI\VEN_1022&DEV_1639&SUBSYS_382917AA&REV_00\4&20C24D55&0&0441'
)

'=== elevated USB reset ===' | Set-Content -LiteralPath $log -Encoding utf8

foreach ($hub in $hubs) {
    "restart hub $hub" | Add-Content -LiteralPath $log
    pnputil /restart-device $hub 2>&1 |
        Out-String | Add-Content -LiteralPath $log
    Start-Sleep -Seconds 2
}

foreach ($controller in $controllers) {
    "restart controller $controller" | Add-Content -LiteralPath $log
    pnputil /restart-device $controller 2>&1 |
        Out-String | Add-Content -LiteralPath $log
    Start-Sleep -Seconds 3
}

'scan' | Add-Content -LiteralPath $log
pnputil /scan-devices 2>&1 | Out-String | Add-Content -LiteralPath $log
Start-Sleep -Seconds 3

Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
    Where-Object {
        $_.InstanceId -match 'VID_0000&PID_0002|VID_343C|VID_2717|VID_18D1'
    } |
    Select-Object Status, FriendlyName, InstanceId, Problem |
    Format-Table -Wrap -AutoSize |
    Out-String |
    Add-Content -LiteralPath $log

'finished' | Add-Content -LiteralPath $log
