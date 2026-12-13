# Optional: reads real IPMI temps and pushes a target fan duty to the ESP32
# over USB serial (so you can drive it off CPU/IOH temps, not just DS18B20).
#
#   - ESP32 must be plugged into this PC (find its COM port in Device Manager).
#   - The ESP32 sketch treats incoming numbers as MANUAL duty and auto-reverts
#     to its own DS18B20 AUTO mode 30s after the last serial command, so if this
#     script stops, the fans fall back to the safe local curve.
#
# Edit the two lines below.

$comPort = "COM3"        # <-- your ESP32 COM port
$server  = "192.168.1.X"      # <-- change to your server IP

$pw   = ConvertTo-SecureString "CHANGE_ME" -AsPlainText -Force
$cred = New-Object System.Management.Automation.PSCredential("USERNAME", $pw)
Import-Module Posh-SSH -ErrorAction Stop

$serial = New-Object System.IO.Ports.SerialPort $comPort, 115200, None, 8, One
$serial.Open()

# Same curve as the ESP32 sketch.
function Get-Duty([double]$t) {
  $cool = 35.0; $hot = 65.0; $dCool = 512; $dHot = 0
  if ($t -le $cool) { return $dCool }
  if ($t -ge $hot)  { return $dHot }
  return [int]($dCool + ($dHot - $dCool) * ($t - $cool) / ($hot - $cool))
}

while ($true) {
  try {
    $s = New-SSHSession -ComputerName $server -Credential $cred -AcceptKey -Force -ConnectionTimeout 20
    $r = Invoke-SSHCommand -SessionId $s.SessionId -Command "echo 'CHANGE_ME' | sudo -S ipmitool sdr type Temperature 2>/dev/null" -TimeOut 30
    Remove-SSHSession -SessionId $s.SessionId | Out-Null

    $temps = @($r.Output | ForEach-Object {
      if ($_ -match '([0-9]+(?:\.[0-9]+)?)\s*degrees C') { [double]$Matches[1] }
    })

    if ($temps.Count -gt 0) {
      $t = ($temps | Measure-Object -Maximum).Maximum   # drive off the hottest sensor
      $duty = Get-Duty $t
      $serial.Write("$duty`n")
      Write-Host ("{0}  temp={1} C  duty={2}" -f (Get-Date -Format HH:mm:ss), $t, $duty)
    }
  } catch {
    Write-Host ("error: {0}" -f $_.Exception.Message)
  }
  Start-Sleep -Seconds 10
}
