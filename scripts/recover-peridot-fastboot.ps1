param(
    [ValidatePattern('^[A-Za-z0-9_-]+$')][string]$Serial = $env:PERIDOT_SERIAL,
    [int]$TimeoutSeconds = 90
)

$ErrorActionPreference = "Stop"
if (-not $Serial) { throw "Specify -Serial or set PERIDOT_SERIAL." }

function Invoke-FastbootBounded {
    param([string[]]$Arguments, [int]$Timeout = 8)
    $outputFile = Join-Path $env:TEMP ("peridot-fastboot-" + [guid]::NewGuid().ToString("N") + ".out")
    $errorFile = Join-Path $env:TEMP ("peridot-fastboot-" + [guid]::NewGuid().ToString("N") + ".err")
    try {
        $process = Start-Process -FilePath "fastboot" -ArgumentList $Arguments `
            -WindowStyle Hidden -PassThru -RedirectStandardOutput $outputFile `
            -RedirectStandardError $errorFile
        if (-not $process.WaitForExit($Timeout * 1000)) {
            Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
            $process.WaitForExit(1000) | Out-Null
            return "TIMEOUT"
        }
        $process.WaitForExit()
        $result = [IO.File]::ReadAllText($outputFile) + [IO.File]::ReadAllText($errorFile)
        if ($process.ExitCode -ne 0 -or $result -match 'FAILED') {
            throw "fastboot failed ($($process.ExitCode)) $result"
        }
        return $result
    }
    finally {
        if ($process) { $process.Dispose() }
        Remove-Item -LiteralPath $outputFile, $errorFile -Force -ErrorAction SilentlyContinue
    }
}

function Get-PhantomPhone {
    $serialId = $Serial.ToUpperInvariant()
    $ids = @(
        "USB\VID_2717&PID_4EE0\$serialId",
        "USB\VID_18D1&PID_D00D\$serialId",
        "USB\VID_2717&PID_FF40\$serialId",
        "USB\VID_2717&PID_D001\$serialId"
    )
    foreach ($id in $ids) {
        $device = Get-PnpDevice -InstanceId $id -ErrorAction SilentlyContinue
        if ($device -and $device.Problem -eq "CM_PROB_PHANTOM") {
            return $device
        }
    }
    return $null
}

function Get-PhoneDescriptorFailure {
    $devices = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue |
        Where-Object {
            $_.InstanceId -match '^USB\\VID_0000&PID_0002\\' -or
            $_.InstanceId -match '^USB\\VID_343C&PID_0000\\'
        }
    foreach ($device in $devices) {
        if ($device.Problem -eq "CM_PROB_FAILED_POST_START" -or
            $device.FriendlyName -match "Descriptor Request Failed") {
            return $device
        }
    }
    return $null
}

function Get-Transport {
    $adb = (& adb devices 2>$null | Select-String -Pattern ("^{0}\s+device$" -f [regex]::Escape($Serial)))
    if ($adb) { return "adb" }
    $fastboot = (& fastboot devices 2>$null | Select-String -Pattern ("^{0}\s+fastboot$" -f [regex]::Escape($Serial)))
    if (-not $fastboot) { return "none" }
    $product = Invoke-FastbootBounded @("-s", $Serial, "getvar", "product")
    if ($product -match '(?m)^(?:\(bootloader\)\s*)?product:\s*peridot\s*$') {
        $userspace = Invoke-FastbootBounded @("-s", $Serial, "getvar", "is-userspace")
        if ($userspace -match "is-userspace:\s*yes") { return "fastbootd" }
        if ($userspace -match "is-userspace:\s*no") { return "bootloader" }
    }
    return "stale-fastboot"
}

if ($MyInvocation.InvocationName -eq '.') { return }
$deadline = (Get-Date).AddSeconds($TimeoutSeconds)
$enteredFastbootd = $false
$requestedBootloader = $false
while ((Get-Date) -lt $deadline) {
    $transport = Get-Transport
    Write-Host ("transport={0}" -f $transport)
    switch ($transport) {
        "adb" {
            if ($enteredFastbootd) { Start-Sleep -Seconds 1; continue }
            if ((& adb -s $Serial shell getprop ro.product.device) -ne 'peridot') { throw 'Unexpected device' }
            & adb -s $Serial reboot fastboot
            if ($LASTEXITCODE) { throw 'ADB fastbootd request failed' }
            $enteredFastbootd = $true
            Start-Sleep -Seconds 6
        }
        "fastbootd" {
            if ($requestedBootloader) { throw 'Still in fastbootd after bootloader request' }
            $result = Invoke-FastbootBounded @("-s", $Serial, "reboot", "bootloader")
            if ($result -eq 'TIMEOUT') { throw 'Bootloader request timed out' }
            $requestedBootloader = $true
            Write-Host $result.Trim()
            Start-Sleep -Seconds 5
        }
        "bootloader" {
            Write-Host "bootloader fastboot is live"
            exit 0
        }
        "stale-fastboot" {
            Write-Warning "USB fastboot enumeration exists but bulk endpoint is unavailable"
            Write-Warning "Stop polling and use a device key reboot or USB re-enumeration"
            exit 2
        }
        default {
            if ($descriptorFailure = Get-PhoneDescriptorFailure) {
                Write-Warning ("The phone USB descriptor failed: {0}" -f $descriptorFailure.InstanceId)
                Write-Warning ("Parent/location must be re-enumerated before fastboot can work")
                & pnputil /scan-devices | Out-Host
                Start-Sleep -Seconds 3
                if ($stillFailed = Get-PhoneDescriptorFailure) {
                    Write-Warning ("The phone descriptor is still unavailable: {0}" -f $stillFailed.InstanceId)
                    Write-Warning "ADB, fastboot, and fastbootd cannot send a recovery command through this endpoint"
                    exit 5
                }
                continue
            }
            if ($phantom = Get-PhantomPhone) {
                Write-Warning ("Windows retains a phantom phone node: {0}" -f $phantom.InstanceId)
                Write-Warning "Requesting one host-side PnP scan before stopping"
                & pnputil /scan-devices | Out-Host
                Start-Sleep -Seconds 3
                if ($stillPhantom = Get-PhantomPhone) {
                    Write-Warning ("The phone is still absent from the hardware tree: {0}" -f $stillPhantom.InstanceId)
                    Write-Warning "ADB, fastboot, and fastbootd cannot recover a device with no USB endpoint"
                    exit 4
                }
                continue
            }
            Start-Sleep -Seconds 2
        }
    }
}
Write-Error "Timed out waiting for peridot bootloader fastboot"
exit 3
