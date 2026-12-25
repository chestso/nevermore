# Test scripts/install.ps1 against the bundle built in this job, using a
# file:// download base so the test needs no network. Installs into a temp
# directory, checks the installed files, PATH entry and binary, then uninstalls
# and checks the cleanup. A tampered checksum must abort before writing.
param([string]$Archive)
$ErrorActionPreference = 'Stop'

if (-not $Archive) {
	$root = Split-Path -Parent $PSScriptRoot
	foreach ($dir in @((Join-Path $root 'build-rel'), $root)) {
		$found = Get-ChildItem -Path $dir -Filter 'nevermore-*-windows-*.zip' -File -ErrorAction SilentlyContinue |
			Select-Object -First 1
		if ($found) { $Archive = $found.FullName; break }
	}
}
if (-not $Archive) { throw 'no Windows bundle archive found' }
$archive = Get-Item -LiteralPath $Archive
if ($archive.Name -notmatch '^nevermore-(.+)-windows-.*\.zip$') {
	throw "unexpected archive name: $($archive.Name)"
}
$version = $Matches[1]

$work = Join-Path $env:RUNNER_TEMP ('nevermore-install-test-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
$installDir = Join-Path $work 'Nevermore'
try {
	Copy-Item -LiteralPath $archive.FullName -Destination (Join-Path $work $archive.Name)
	$zip = Join-Path $work $archive.Name
	$hash = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
	"$hash  $($archive.Name)" | Set-Content -LiteralPath (Join-Path $work 'SHA256SUMS') -Encoding ascii
	$base = 'file:///' + (($work -replace '\\', '/').TrimStart('/'))

	$installer = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'install.ps1') -Raw

	$env:NEVERMORE_VERSION = "v$version"
	$env:NEVERMORE_DOWNLOAD_BASE = $base
	$env:NEVERMORE_INSTALL_DIR = $installDir
	Remove-Item Env:NEVERMORE_UNINSTALL, Env:NEVERMORE_NO_PATH -ErrorAction SilentlyContinue
	$installer | Invoke-Expression

	$exe = Join-Path $installDir 'nevermore.exe'
	if (-not (Test-Path -LiteralPath $exe)) { throw 'nevermore.exe missing after install' }
	foreach ($f in @('README-PORTABLE.txt', 'licenses\nacre.txt')) {
		if (-not (Test-Path -LiteralPath (Join-Path $installDir $f))) {
			throw "bundle file missing after install: $f"
		}
	}
	$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
	if (-not ($userPath -split ';' | Where-Object { $_ -ieq $installDir })) {
		throw 'installer did not add the user PATH entry'
	}
	$out = & $exe --version | Out-String
	if ($out -notmatch [Regex]::Escape($version)) {
		throw "installed nevermore reports '$($out.Trim())', expected $version"
	}
	Write-Host "installed nevermore reports: $($out.Trim())"

	$env:NEVERMORE_UNINSTALL = '1'
	$installer | Invoke-Expression
	if (Test-Path -LiteralPath $installDir) { throw 'uninstall left the install directory behind' }
	$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
	if ($userPath -and ($userPath -split ';' | Where-Object { $_ -ieq $installDir })) {
		throw 'uninstall left the user PATH entry behind'
	}

	# A tampered checksum must abort before anything is written.
	$bad = Join-Path $work 'bad'
	$badInstall = Join-Path $work 'NevermoreBad'
	New-Item -ItemType Directory -Path $bad | Out-Null
	Copy-Item -LiteralPath $zip -Destination (Join-Path $bad $archive.Name)
	"0000000000000000000000000000000000000000000000000000000000000000  $($archive.Name)" |
		Set-Content -LiteralPath (Join-Path $bad 'SHA256SUMS') -Encoding ascii
	$env:NEVERMORE_DOWNLOAD_BASE = 'file:///' + (($bad -replace '\\', '/').TrimStart('/'))
	$env:NEVERMORE_INSTALL_DIR = $badInstall
	$env:NEVERMORE_NO_PATH = '1'
	Remove-Item Env:NEVERMORE_UNINSTALL -ErrorAction SilentlyContinue
	$failed = $false
	try {
		$installer | Invoke-Expression
	} catch {
		$failed = $true
		if ($_.Exception.Message -notmatch 'checksum mismatch') {
			throw "tampered install did not fail on the checksum: $($_.Exception.Message)"
		}
	}
	if (-not $failed) { throw 'installer accepted a checksum mismatch' }
	if (Test-Path -LiteralPath $badInstall) { throw 'tampered install wrote files' }
} finally {
	Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
	Remove-Item Env:NEVERMORE_VERSION, Env:NEVERMORE_DOWNLOAD_BASE, Env:NEVERMORE_INSTALL_DIR,
		Env:NEVERMORE_UNINSTALL, Env:NEVERMORE_NO_PATH -ErrorAction SilentlyContinue
}
Write-Host 'installer test passed'
