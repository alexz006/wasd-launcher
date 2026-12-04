# Deploys the WASD Launcher push relay (worker.js next to this file) to Cloudflare and attaches your domain to it.
#
#   .\deploy.ps1 -Domain push.example.com -Token <Cloudflare API token>
#
# -Domain     the address of the relay. Its zone (example.com) must already be in your Cloudflare account.
#             The DNS record and the certificate for the domain are made by Cloudflare itself.
# -Token      a Cloudflare API token, or set the environment variable CLOUDFLARE_API_TOKEN.
#             Do not write the token into this file.
# -AccountId  optional (or CLOUDFLARE_ACCOUNT_ID). Default: the account that owns the zone.
# -Name       optional name of the Worker, "wasd-launcher-push" by default.
#
# Permissions the token needs (Cloudflare dashboard: My Profile, API Tokens, Create Custom Token):
#   Account | Workers Scripts | Edit    upload the Worker with its Durable Object, attach the domain to it
#   Zone    | Workers Routes  | Edit    attach the domain (for the zone of the domain)
#   Zone    | Zone            | Read    find the zone of the domain
# The template "Edit Cloudflare Workers" has all of these.
#
# After it finishes, put the address into push.html (const RELAY) and build the launcher.
# Run it again to update the Worker. Subscriptions and waiting messages are kept.
param(
  [Parameter(Mandatory = $true)][string]$Domain,
  [string]$Token = $env:CLOUDFLARE_API_TOKEN,
  [string]$AccountId = $env:CLOUDFLARE_ACCOUNT_ID,
  [string]$Name = 'wasd-launcher-push'
)
$ErrorActionPreference = 'Stop'
if (-not $Token) { throw 'No token: pass -Token or set CLOUDFLARE_API_TOKEN.' }
$Domain = ($Domain.Trim().ToLower() -replace '^https?://', '') -replace '/.*$', ''
$api = 'https://api.cloudflare.com/client/v4'
$headers = @{ Authorization = "Bearer $Token" }

function Invoke-Cf([string]$Method, [string]$Path, $Body) {
  try {
    if ($null -ne $Body) { return Invoke-RestMethod -Method $Method -Uri "$api$Path" -Headers $headers -ContentType 'application/json' -Body ($Body | ConvertTo-Json -Depth 6 -Compress) }
    return Invoke-RestMethod -Method $Method -Uri "$api$Path" -Headers $headers
  } catch {
    $detail = $_.ErrorDetails.Message; if (-not $detail) { $detail = $_.Exception.Message }
    throw "Cloudflare refused $Method $Path : $detail"
  }
}

# 1. The zone of the domain: push.example.com -> example.com
$zone = $null
$labels = $Domain.Split('.')
for ($i = 0; $i -lt $labels.Count - 1 -and -not $zone; $i++) {
  $found = Invoke-Cf GET ("/zones?name=" + ($labels[$i..($labels.Count - 1)] -join '.'))
  if ($found.result.Count) { $zone = $found.result[0] }
}
if (-not $zone) { throw "No zone for $Domain in this Cloudflare account (or the token cannot read it)." }
if (-not $AccountId) { $AccountId = $zone.account.id }
Write-Host "Zone: $($zone.name)"

# 2. The Worker. The Durable Object class is declared once, on the first upload.
$exists = @((Invoke-Cf GET "/accounts/$AccountId/workers/scripts").result | Where-Object { $_.id -eq $Name }).Count -gt 0
$meta = @{
  main_module        = 'worker.js'
  compatibility_date = '2025-09-01'
  bindings           = @(@{ type = 'durable_object_namespace'; name = 'DEVICE'; class_name = 'Device' })
}
if (-not $exists) { $meta.migrations = @{ new_tag = 'v1'; new_sqlite_classes = @('Device') } }
Add-Type -AssemblyName System.Net.Http
$form = New-Object System.Net.Http.MultipartFormDataContent
$form.Add((New-Object System.Net.Http.StringContent(($meta | ConvertTo-Json -Depth 6 -Compress), [Text.Encoding]::UTF8, 'application/json')), 'metadata')
$code = New-Object System.Net.Http.StringContent([IO.File]::ReadAllText((Join-Path $PSScriptRoot 'worker.js')), [Text.Encoding]::UTF8)
$code.Headers.ContentType = [System.Net.Http.Headers.MediaTypeHeaderValue]::Parse('application/javascript+module')
$form.Add($code, 'worker.js', 'worker.js')
$client = New-Object System.Net.Http.HttpClient
$client.DefaultRequestHeaders.Authorization = New-Object System.Net.Http.Headers.AuthenticationHeaderValue('Bearer', $Token)
$answer = $client.PutAsync("$api/accounts/$AccountId/workers/scripts/$Name", $form).Result
if (-not $answer.IsSuccessStatusCode) { throw "Cloudflare refused the Worker upload: $($answer.Content.ReadAsStringAsync().Result)" }
if ($exists) { Write-Host "Worker: $Name (updated)" } else { Write-Host "Worker: $Name (created)" }

# 3. The domain
[void](Invoke-Cf PUT "/accounts/$AccountId/workers/domains" @{ hostname = $Domain; service = $Name; environment = 'production'; zone_id = $zone.id })
Write-Host "Domain: $Domain attached, waiting for it to answer"

# 4. Wait until the relay answers on the domain (the certificate takes a minute or two the first time)
$up = $false
for ($try = 0; $try -lt 48 -and -not $up; $try++) {
  try { $up = (Invoke-WebRequest -UseBasicParsing -TimeoutSec 10 "https://$Domain/").Content -match 'push relay' } catch { }
  if (-not $up) { Start-Sleep -Seconds 5 }
}
if (-not $up) { throw "The Worker is deployed, but https://$Domain/ does not answer yet. Try opening it in a few minutes." }
Write-Host "[OK] The relay is up: https://$Domain"
Write-Host "Put this address into push.html (const RELAY) and build the launcher."
