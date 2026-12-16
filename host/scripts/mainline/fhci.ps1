# Fake HCI backend fallback for -Bluetooth (same protocol as fhci.py).
# Pure ASCII so Windows PowerShell 5.1 can run it without Python installed.
param([int]$Port = 7001)

$ErrorActionPreference = 'Stop'
$localName = New-Object byte[] 248
$nameBytes = [Text.Encoding]::ASCII.GetBytes('Android Emulator')
[Array]::Copy($nameBytes, 0, $localName, 0, $nameBytes.Length)

$table = @{}
$table[0x0c03] = [byte[]]@()
$table[0x1001] = [byte[]]@(0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff)
$table[0x1002] = New-Object byte[] 64
for ($i = 0; $i -lt 64; $i++) { $table[0x1002][$i] = 0xff }
$table[0x1003] = [byte[]]@(0x0b,0x00,0x00,0x0b,0x00,0x00,0x00,0x00)
$table[0x1005] = [byte[]]@(0xfd,0x03,0x00,0x08,0x00)
$table[0x1009] = [byte[]]@(0x11,0x22,0x33,0x44,0x55,0x66)
$table[0x0c14] = $localName
$table[0x0c23] = [byte[]]@(0x00,0x00,0x00)
$table[0x0c25] = [byte[]]@(0x01,0x02,0x03)
$table[0x2002] = [byte[]]@(0xfd,0x03,0x08)
$table[0x2003] = [byte[]]@(0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00)
$table[0x0c6d] = [byte[]]@()

function Read-Exact($stream, [int]$count) {
  $buf = New-Object byte[] $count
  $got = 0
  while ($got -lt $count) {
    $n = $stream.Read($buf, $got, $count - $got)
    if ($n -le 0) { return $null }
    $got += $n
  }
  return ,$buf
}

function Build-Packet([int]$op) {
  $params = $table[$op]
  if ($null -eq $params) { $params = [byte[]]@() }
  $payload = New-Object byte[] (4 + $params.Length)
  $payload[0] = 0x01
  $payload[1] = [byte]($op -band 0xff)
  $payload[2] = [byte](($op -shr 8) -band 0xff)
  $payload[3] = 0x00
  if ($params.Length -gt 0) { [Array]::Copy($params, 0, $payload, 4, $params.Length) }
  $out = New-Object byte[] (3 + $payload.Length)
  $out[0] = 0x04
  $out[1] = 0x0e
  $out[2] = [byte]$payload.Length
  [Array]::Copy($payload, 0, $out, 3, $payload.Length)
  return ,$out
}

$listener = New-Object Net.Sockets.TcpListener([Net.IPAddress]::Loopback, $Port)
$listener.Start()
[Console]::Out.WriteLine(('fake HCI listening 127.0.0.1:{0}' -f $Port))
[Console]::Out.Flush()

while ($true) {
  $client = $listener.AcceptTcpClient()
  [Console]::Out.WriteLine('client connected')
  [Console]::Out.Flush()
  try {
    $stream = $client.GetStream()
    while ($true) {
      $hdr = Read-Exact $stream 1
      if ($null -eq $hdr) { break }
      if ($hdr[0] -ne 0x01) { continue }
      $rest = Read-Exact $stream 3
      if ($null -eq $rest) { break }
      $op = [int]$rest[0] -bor ([int]$rest[1] -shl 8)
      $plen = [int]$rest[2]
      if ($plen -gt 0) {
        $tmp = Read-Exact $stream $plen
        if ($null -eq $tmp) { break }
      }
      $resp = Build-Packet $op
      $stream.Write($resp, 0, $resp.Length)
      $stream.Flush()
    }
  } catch {
    [Console]::Out.WriteLine(('client closed: {0}' -f $_.Exception.Message))
    [Console]::Out.Flush()
  } finally {
    $client.Close()
  }
  [Console]::Out.WriteLine('client closed')
  [Console]::Out.Flush()
}