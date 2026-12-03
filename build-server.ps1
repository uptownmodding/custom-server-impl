#requires -Version 5.1
<# Build a distinct 32-bit Windows server from the APX pool-patched source bundle.
   Does not alter APX, install global tools, or install a game binary by default. #>
[CmdletBinding()]
param(
    [string]$GameRoot,
    [string]$SourceArchive,
    [string]$OutputDirectory,
    [string]$BuildWorkspace,
    [switch]$Install,
    [switch]$PrepareOnly,
    [switch]$Test,
    [ValidateRange(1,16)][int]$Jobs = 4
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$server = $PSScriptRoot
$root = if ($BuildWorkspace) { [IO.Path]::GetFullPath($BuildWorkspace) } else { $server }
if (!$OutputDirectory) { $OutputDirectory = $server }
$OutputDirectory = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$source = Join-Path $root 'build\cod4x-server-src'
$cache = Join-Path $server '.cache'
$logs = Join-Path $server 'logs'
$revision = 'ddd65fce1a1093017bad2dbb6840d75d11c0d56f'
$baselineHashes = @(
    '40EF74FB829CABF0184E964B14F4CF1E34C43A5E0EFAD62008C7F664F269B2AB'
    '462DF9B1A0880B1E986410BDC6B89483462574C0DE74823456AB67DD42395F1F'
)
$poolHash = '2EF6FA2F6CEA9AA9D3B1C64ADC4E6E4501E32D030C9A6EBC87A2DBCBE1415E5D'
$gccHash = 'ADB84B70094C0225DD30187FF995E311D19424B1EB8F60934C60E4903297F946'
$nasmZipHash = 'E0BA5157007ABC7B1A65118A96657A961DDf55F7E3F632EE035366DFCE039CA4'
$nasmExeHash = '5F59C792CC3B92316A4E6D61CAE192588A0D8F8FA30B33988A0F2230E5A9C22C'
$patch = Join-Path $server 'patches\native-pg.patch'
$chatPatch = Join-Path $server 'patches\native-chat.patch'
$inspectPatch = Join-Path $server 'patches\native-inspect.patch'
$adminPatch = Join-Path $server 'patches\native-admin.patch'
$verificationSource = $source
$previousPath = $env:Path
$previousOS = $env:OS
$previousGitCeiling = $env:GIT_CEILING_DIRECTORIES
$bundledBaseline = Join-Path $server 'upstream\apx-cod4x-build-source.zip'
if (!$SourceArchive) { $SourceArchive = $bundledBaseline }
$SourceArchive = [IO.Path]::GetFullPath($SourceArchive)
if ($Install -and !$GameRoot) { throw 'Specify -GameRoot to install into a CoD4 directory.' }

function Assert-Hash([string]$Path, [string]$Hash) {
    if (!(Test-Path -LiteralPath $Path -PathType Leaf)) { throw "Required input not found: $Path" }
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Hash) {
        throw "SHA256 mismatch: $Path. Refusing an unverified build input."
    }
}
function Get-PortableArchive([string]$Path, [string]$Url, [string]$Hash) {
    if (!(Test-Path -LiteralPath $Path)) {
        $temporary = $Path + '.download'
        try {
            [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
            Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $temporary -TimeoutSec 90
            Assert-Hash $temporary $Hash
            Move-Item -LiteralPath $temporary -Destination $Path -Force
        } finally {
            if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
        }
    }
    Assert-Hash $Path $Hash
}
function Hash-Bytes([byte[]]$Bytes) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($Bytes)).Replace('-','') }
    finally { $sha.Dispose() }
}
function Read-Entry($Entry) {
    $inputStream = $Entry.Open()
    $memory = [IO.MemoryStream]::new()
    try { $inputStream.CopyTo($memory); return ,$memory.ToArray() }
    finally { $inputStream.Dispose(); $memory.Dispose() }
}
function Install-Uptown([string]$Binary) {
    if (!$Install) { return }
    $destination = Join-Path $GameRoot 'uptown_cod4x_dedrun.exe'
    if ((Test-Path -LiteralPath $destination) -and
        (Get-FileHash $destination).Hash -eq (Get-FileHash $Binary).Hash) { return }
    # A locked running executable causes a clear error, not a process stop.
    Copy-Item -LiteralPath $Binary -Destination $destination -Force
    Write-Host "Installed only the distinct executable: $destination"
}

try {
    New-Item -ItemType Directory -Force -Path $cache, $logs, (Join-Path $OutputDirectory 'bin') | Out-Null
    $baselineHash = (Get-FileHash -LiteralPath $SourceArchive -Algorithm SHA256).Hash
    if ($baselineHash -notin $baselineHashes) { throw "Unverified CoD4X source archive: $SourceArchive" }
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [IO.Compression.ZipFile]::OpenRead($SourceArchive)
    try {
        $entries = @($archive.Entries | Where-Object { $_.Name })
        $stockPools = [Text.Encoding]::UTF8.GetString((Read-Entry ($archive.GetEntry('src/db_load.cpp'))))
        $poolNewline = if ($stockPools.Contains("`r`n")) { "`r`n" } else { "`n" }
        $serverPools = $stockPools.Replace('g_poolSize[ASSET_TYPE_TECHNIQUE_SET] = 1024;',
            'g_poolSize[ASSET_TYPE_TECHNIQUE_SET] = 2048;').Replace('  g_poolSizeModified[ASSET_TYPE_WEAPON] = true;',
            ('  g_poolSizeModified[ASSET_TYPE_WEAPON] = true;' + $poolNewline + '  g_poolSizeModified[ASSET_TYPE_TECHNIQUE_SET] = true;'))
        $serverPoolBytes = [Text.Encoding]::UTF8.GetBytes($serverPools)
        $serverPoolHash = Hash-Bytes $serverPoolBytes
        # Refuse path traversal before extracting the authenticated archive.
        foreach ($entry in $entries) {
            if ($entry.FullName -match '(^[/\\]|(^|[/\\])\.\.([/\\]|$)|:)') {
                throw 'Unsafe source archive path.'
            }
        }
        if (!(Test-Path -LiteralPath $source)) {
            New-Item -ItemType Directory -Path $source -Force | Out-Null
            [IO.Compression.ZipFile]::ExtractToDirectory($SourceArchive, $source)
        }
        $git = (Get-Command git.exe -ErrorAction Stop).Source
        # git apply does not require a repository. Accept only the exact patch
        # forward or reverse; never reset or delete local work in this copy.
        # Stop Git from discovering the enclosing repository and ignoring patch paths.
        $gitCeilings = @((Split-Path -Parent $source), $cache)
        if ($previousGitCeiling) { $gitCeilings += $previousGitCeiling }
        $env:GIT_CEILING_DIRECTORIES = $gitCeilings -join [IO.Path]::PathSeparator
        function Test-AppliedPatch([string]$PatchFile, [string]$LogName) {
            $ErrorActionPreference = 'Continue'
            & $git -C $verificationSource apply --reverse --check $PatchFile 2> (Join-Path $logs $LogName)
            return $LASTEXITCODE -eq 0
        }
        $adminPatched = Test-AppliedPatch $adminPatch 'admin-patch-check.log'
        if ($adminPatched) {
            # Undo the last overlay on private copies so earlier overlapping
            # patch contexts and baseline verification remain exact.
            $verificationSource = Join-Path $cache ('admin-verify-' + [Guid]::NewGuid().ToString('N'))
            New-Item -ItemType Directory -Path (Join-Path $verificationSource 'src') | Out-Null
            foreach ($name in @('g_sv_cmds.c','sv_main.c','sv_client.c','sv_banlist.c','sv_cmds.c','scr_vm_functions.c','scr_vm_main.c')) {
                Copy-Item -LiteralPath (Join-Path $source ('src\' + $name)) -Destination (Join-Path $verificationSource 'src')
            }
            Copy-Item -LiteralPath (Join-Path $source 'makefile') -Destination $verificationSource
            & $git -C $verificationSource apply --reverse $adminPatch
            if ($LASTEXITCODE) { throw 'Admin patch verification failed.' }
        }
        $alreadyPatched = Test-AppliedPatch $patch 'patch-check.log'
        $chatPatched = Test-AppliedPatch $chatPatch 'chat-patch-check.log'
        $inspectPatched = Test-AppliedPatch $inspectPatch 'inspect-patch-check.log'
        if ($adminPatched -and (!$alreadyPatched -or !$chatPatched -or !$inspectPatched)) {
            throw 'An earlier overlay is missing from the admin-patched source.'
        }
        if (!$inspectPatched) {
            & $git -C $source apply --check $inspectPatch
            if ($LASTEXITCODE) { throw 'Inspect patch conflicts with the private source copy.' }
        }
        if (!$alreadyPatched) {
            & $git -C $source apply --check $patch
            if ($LASTEXITCODE) { throw 'Native patch conflicts with the private source copy.' }
        }
        if (!$chatPatched) {
            & $git -C $source apply --check $chatPatch
            if ($LASTEXITCODE) { throw 'Chat patch conflicts with the private source copy.' }
        }
        # Compare every baseline file, including db_load.cpp. Integration
        # files may differ ONLY by the reviewed native patch, checked below.
        foreach ($entry in $entries) {
            $path = Join-Path $source $entry.FullName
            if ($entry.FullName -eq 'src/db_load.cpp' -and (Get-FileHash -LiteralPath $path).Hash -eq $serverPoolHash) { continue }
            if ($adminPatched -and $entry.FullName -in @('src/g_sv_cmds.c','src/sv_main.c','src/sv_client.c','src/sv_banlist.c','src/sv_cmds.c','src/scr_vm_functions.c')) {
                $path = Join-Path $verificationSource $entry.FullName
            }
            if ($alreadyPatched -and $entry.FullName -eq 'makefile') { continue }
            if (($alreadyPatched -or $chatPatched -or $inspectPatched) -and $entry.FullName -eq 'src/scr_vm_main.c') { continue }
            if ($chatPatched -and $entry.FullName -eq 'src/g_sv_cmds.c') { continue }
            Assert-Hash $path (Hash-Bytes (Read-Entry $entry))
        }
        if ($alreadyPatched -or $chatPatched -or $inspectPatched) {
            # Compare the exact expected modified bytes, not just patch context.
            $vm = [Text.Encoding]::UTF8.GetString((Read-Entry ($archive.GetEntry('src/scr_vm_main.c'))))
            $vmNewline = if ($vm.Contains("`r`n")) { "`r`n" } else { "`n" }
            if ($alreadyPatched) {
                $vm = $vm.Replace('#include "scr_vm_functions.h"', ('#include "scr_vm_functions.h"' + $vmNewline + '#include "uptown_pg_gsc.h"'))
                $vm = $vm.Replace(('void Scr_AddStockFunctions()' + $vmNewline + '{'), ('void Scr_AddStockFunctions()' + $vmNewline + '{' + $vmNewline + "`tUptown_PG_Register();"))
            }
            if ($chatPatched) {
                $command = '    script_CallBacks_new[SCR_CB_SCRIPTCOMMAND] = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_ScriptCommand", 0);'
                # The pinned chat patch contains both LF and CRLF additions.
                $vm = $vm.Replace(($command + $vmNewline), ($command + "`n" +
                    '    script_CallBacks_new[SCR_CB_SAY] = GScr_LoadScriptAndLabel("maps/mp/gametypes/_callbacksetup", "CodeCallback_ChatDelivered", 0);' + $vmNewline))
                $chat = [Text.Encoding]::UTF8.GetString((Read-Entry ($archive.GetEntry('src/g_sv_cmds.c'))))
                $nl = if ($chat.Contains("`r`n")) { "`r`n" } else { "`n" }
                $include = '#include "cscr_stringlist.h"'
                $chat = $chat.Replace(($include + $nl), ($include + "`n" + '#include "uptown_chat.h"' + $nl))
                $anchor = '    if (ent->client->sess.cs.team == TEAM_FREE || ent->client->sess.cs.team == TEAM_SPECTATOR)'
                $chat = $chat.Replace($anchor, ('    if (Uptown_Chat_Deliver(other, ent->s.number, mode, ent->client->sess.sessionState != SESS_STATE_PLAYING, name, message))' +
                    "`n        return;`n`n" + $anchor))
                Assert-Hash (Join-Path $verificationSource 'src\g_sv_cmds.c') (Hash-Bytes ([Text.Encoding]::UTF8.GetBytes($chat)))
            }
            if ($inspectPatched) {
                $vm = $vm.Replace('#include "q_shared.h"', ('#include "uptown_inspect.h"' + $vmNewline + '#include "q_shared.h"'))
                $methods = 'void Scr_AddStockMethods()' + $vmNewline + '{'
                $vm = $vm.Replace($methods, ($methods + $vmNewline + '    Uptown_Inspect_Register();'))
            }
            Assert-Hash (Join-Path $source 'src\scr_vm_main.c') (Hash-Bytes ([Text.Encoding]::UTF8.GetBytes($vm)))
        }
        if ($alreadyPatched) {
            $mk = [Text.Encoding]::UTF8.GetString((Read-Entry ($archive.GetEntry('makefile'))))
            $mkNewline = if ($mk.Contains("`r`n")) { "`r`n" } else { "`n" }
            $mk = $mk.Replace('C_SOURCES=$(wildcard $(SRC_DIR)/*.c)', '# Explicit native overlay inputs (excluded from the wildcard to avoid duplicates).' + $mkNewline +
                'PG_SOURCES=$(SRC_DIR)/uptown_pg_transport.c $(SRC_DIR)/uptown_pg_gsc.c' + $mkNewline +
                'C_SOURCES=$(filter-out $(PG_SOURCES),$(wildcard $(SRC_DIR)/*.c)) $(PG_SOURCES)')
            Assert-Hash (Join-Path $source 'makefile') (Hash-Bytes ([Text.Encoding]::UTF8.GetBytes($mk)))
        } else {
            & $git -C $source apply $patch
            if ($LASTEXITCODE) { throw 'Native patch application failed.' }
        }
        if (!$chatPatched) {
            & $git -C $source apply $chatPatch
            if ($LASTEXITCODE) { throw 'Chat patch application failed.' }
        }
        if (!$inspectPatched) {
            & $git -C $source apply $inspectPatch
            if ($LASTEXITCODE) { throw 'Inspect patch application failed.' }
        }
        if (!$adminPatched) {
            & $git -C $source apply --check $adminPatch
            if ($LASTEXITCODE) { throw 'Admin patch conflicts with the private source copy.' }
            & $git -C $source apply $adminPatch
            if ($LASTEXITCODE) { throw 'Admin patch application failed.' }
        }
        $overlayFiles = @(Get-ChildItem -LiteralPath (Join-Path $server 'native') -File | Sort-Object Name)
        foreach ($file in $overlayFiles) {
            Copy-Item -LiteralPath $file.FullName -Destination (Join-Path $source ('src\' + $file.Name)) -Force
        }
        $allowed = @{}
        foreach ($entry in $entries) { $allowed[$entry.FullName] = $true }
        foreach ($file in $overlayFiles) { $allowed['src/' + $file.Name] = $true }
        foreach ($file in (Get-ChildItem -LiteralPath (Join-Path $source 'src') -Recurse -File)) {
            $relative = $file.FullName.Substring($source.Length + 1).Replace('\','/')
            if ($file.Extension -in @('.c','.cpp','.h','.hpp','.asm') -and !$allowed.ContainsKey($relative)) {
                throw "Unexpected compilable source in private build tree: $relative"
            }
        }
        $poolSource = Join-Path $source 'src\db_load.cpp'
        if ((Get-FileHash -LiteralPath $poolSource).Hash -ne $serverPoolHash) {
            Assert-Hash $poolSource $poolHash
            [IO.File]::WriteAllBytes($poolSource, $serverPoolBytes)
        }
        Assert-Hash $poolSource $serverPoolHash
        Copy-Item -LiteralPath (Join-Path $source 'License.md') -Destination (Join-Path $OutputDirectory 'LICENSE.md') -Force
        if ($PrepareOnly) { Write-Host "Prepared verified private source: $source"; return }

        $gccArchive = Join-Path $cache 'mingw32.7z'
        Get-PortableArchive $gccArchive 'https://downloads.sourceforge.net/mingw-w64/i686-8.1.0-release-posix-dwarf-rt_v6-rev0.7z' $gccHash
        $toolRoot = Join-Path $cache 'toolchain'
        $toolchain = Join-Path $toolRoot 'mingw32\bin'
        if (!(Test-Path -LiteralPath (Join-Path $toolchain 'gcc.exe'))) {
            New-Item -ItemType Directory -Force -Path $toolRoot | Out-Null
            & (Join-Path $env:SystemRoot 'System32\tar.exe') -xf $gccArchive -C $toolRoot
            if ($LASTEXITCODE) { throw 'Portable GCC extraction failed.' }
        }
        $nasm = $null
        $installedNasm = Get-Command nasm.exe -ErrorAction SilentlyContinue
        $candidates = @((Join-Path $cache 'nasm-3.01\nasm.exe'), (Join-Path $env:ProgramFiles 'NASM\nasm.exe'))
        if ($installedNasm) { $candidates += $installedNasm.Source }
        foreach ($candidate in $candidates) {
            if ((Test-Path -LiteralPath $candidate) -and (Get-FileHash $candidate).Hash -eq $nasmExeHash) {
                $nasm = $candidate; break
            }
        }
        if (!$nasm) {
            $nasmArchive = Join-Path $cache 'nasm-3.01-win64.zip'
            Get-PortableArchive $nasmArchive 'https://www.nasm.us/pub/nasm/releasebuilds/3.01/win64/nasm-3.01-win64.zip' $nasmZipHash
            [IO.Compression.ZipFile]::ExtractToDirectory($nasmArchive, $cache)
            $nasm = Join-Path $cache 'nasm-3.01\nasm.exe'
        }
        Assert-Hash $nasm $nasmExeHash
        $gcc = Join-Path $toolchain 'gcc.exe'
        $make = Join-Path $toolchain 'mingw32-make.exe'
        $env:Path = $toolchain + ';' + (Split-Path $nasm) + ';' + $env:SystemRoot + '\System32;' + $env:Path
        $env:OS = 'Windows_NT'
        if (((& $gcc -dumpmachine) -join '') -ne 'i686-w64-mingw32' -or
            ((& $gcc -dumpversion) -join '') -ne '8.1.0') { throw 'Expected pinned i686 GCC 8.1.0.' }
        $makeArgs = @(('-j' + $Jobs), 'SHELL=cmd.exe', 'MAKE=mingw32-make.exe',
            'BUILD_NUMBER=0', 'BUILD_BRANCH=uptown_deathrun', ('BUILD_REVISION=' + $revision))
        Push-Location $source
        try {
            & $make @makeArgs mbedtls tomcrypt *> (Join-Path $logs 'server-libraries.log')
            if ($LASTEXITCODE) { throw "Support libraries failed; see $logs\server-libraries.log" }
            & $make @makeArgs bin/uptown_cod4x_dedrun.exe TARGETNAME=uptown_cod4x_dedrun *> (Join-Path $logs 'server-compile.log')
            if ($LASTEXITCODE) { throw "Server compile/link failed; see $logs\server-compile.log" }
        } finally { Pop-Location }
        $output = Join-Path $OutputDirectory 'bin\uptown_cod4x_dedrun.exe'
        Copy-Item -LiteralPath (Join-Path $source 'bin\uptown_cod4x_dedrun.exe') -Destination $output -Force
        # Inspect PE rather than trusting a filename or compiler command line.
        $binary = [IO.File]::ReadAllBytes($output)
        $pe = [BitConverter]::ToInt32($binary, 0x3c)
        if ([BitConverter]::ToUInt16($binary, $pe + 4) -ne 0x14c) { throw 'Output is not PE i386.' }
        if ($Test) {
            $harness = Join-Path $OutputDirectory 'bin\transport-harness.exe'
            & $gcc -std=gnu11 -Wall -Wextra -Werror -O1 -m32 -static -static-libgcc '-DWINVER=0x501' `
                ('-I' + (Join-Path $server 'native')) (Join-Path $server 'native\uptown_pg_transport.c') `
                (Join-Path $server 'tests\transport_harness.c') -lws2_32 -o $harness *> (Join-Path $logs 'harness-compile.log')
            if ($LASTEXITCODE) { throw "Harness compilation failed; see $logs\harness-compile.log" }
            & python (Join-Path $server 'tests\test_connector.py') --harness $harness
            if ($LASTEXITCODE) { throw 'Connector tests failed.' }
        }
        # Complete corresponding source: all authenticated baseline files,
        # replacing only the integration files and adding this complete overlay,
        # build recipe, patch, test sources and instructions. No objects/secrets.
        $bundleFiles = @{}
        foreach ($entry in $entries) { $bundleFiles[$entry.FullName] = Join-Path $source $entry.FullName }
        foreach ($file in $overlayFiles) { $bundleFiles['src/' + $file.Name] = Join-Path $source ('src\' + $file.Name) }
        foreach ($directory in @('native','patches','tests')) {
            foreach ($file in (Get-ChildItem -LiteralPath (Join-Path $server $directory) -Recurse -File |
                Where-Object { $_.Extension -ne '.pyc' })) {
                $bundleFiles['UPTOWN_BUILD/server/' + $file.FullName.Substring($server.Length + 1).Replace('\','/')] = $file.FullName
            }
        }
        $bundleFiles['UPTOWN_BUILD/server/README.md'] = Join-Path $server 'README.md'
        $bundleFiles['UPTOWN_BUILD/server/build-server.ps1'] = $PSCommandPath
        $bundleFiles['UPTOWN_BUILD/server/upstream/apx-cod4x-build-source.zip'] = $bundledBaseline
        if (Test-Path -LiteralPath (Join-Path $root 'admin\moderation.proto')) {
            $bundleFiles['UPTOWN_BUILD/tools/test_moderation.py'] = Join-Path $root 'tools\test_moderation.py'
            foreach ($name in @('__init__.py','__main__.py','moderation.proto','moderation_pb2.py','moderation_pb2_grpc.py','service.py','requirements.txt','README.md')) {
                $bundleFiles['UPTOWN_BUILD/admin/' + $name] = Join-Path $root ('admin\' + $name)
            }
        }
        $sourceHashes = [ordered]@{}
        foreach ($relative in ($bundleFiles.Keys | Sort-Object)) {
            $sourceHashes[$relative] = (Get-FileHash -LiteralPath $bundleFiles[$relative] -Algorithm SHA256).Hash
        }
        $temporary = Join-Path $cache 'uptown-cod4x-source.zip'
        if (Test-Path -LiteralPath $temporary) { Remove-Item -LiteralPath $temporary }
        $zip = [IO.Compression.ZipFile]::Open($temporary, [IO.Compression.ZipArchiveMode]::Create)
        try {
            foreach ($relative in $sourceHashes.Keys) {
                $entry = $zip.CreateEntry($relative, [IO.Compression.CompressionLevel]::Optimal)
                $entry.LastWriteTime = [DateTimeOffset]::new(1980,1,1,0,0,0,[TimeSpan]::Zero)
                $inputStream = [IO.File]::OpenRead($bundleFiles[$relative])
                $outputStream = $entry.Open()
                try { $inputStream.CopyTo($outputStream) } finally { $inputStream.Dispose(); $outputStream.Dispose() }
            }
        } finally { $zip.Dispose() }
        $sourceZip = Join-Path $OutputDirectory 'uptown-cod4x-source.zip'
        Move-Item -LiteralPath $temporary -Destination $sourceZip -Force
        $metadata = [ordered]@{
            upstream = 'https://github.com/callofduty4x/CoD4x_Server'
            revision = $revision
            baselineArchiveSHA256 = $baselineHash
            assetPoolSourceSHA256 = $serverPoolHash
            patchSHA256 = (Get-FileHash $patch).Hash
            adminPatchSHA256 = (Get-FileHash $adminPatch).Hash
            buildScriptSHA256 = (Get-FileHash $PSCommandPath).Hash
            compilerArchiveSHA256 = $gccHash
            compilerSHA256 = (Get-FileHash $gcc).Hash
            nasmSHA256 = (Get-FileHash $nasm).Hash
            executableSHA256 = (Get-FileHash $output).Hash
            sourceSHA256 = (Get-FileHash $sourceZip).Hash
            machine = 'PE i386'; testsRun = [bool]$Test
            sourceFilesSHA256 = $sourceHashes
        }
        [IO.File]::WriteAllText((Join-Path $OutputDirectory 'build.json'), ($metadata | ConvertTo-Json -Depth 5))
        Install-Uptown $output
        Write-Host "Built (not installed unless -Install): $output" -ForegroundColor Green
        Write-Host "Complete corresponding source: $sourceZip"
    } finally { $archive.Dispose() }
} finally {
    if ($verificationSource -ne $source -and (Test-Path -LiteralPath $verificationSource -PathType Container)) {
        foreach ($name in @('g_sv_cmds.c','sv_main.c','sv_client.c','sv_banlist.c','sv_cmds.c','scr_vm_functions.c','scr_vm_main.c')) {
            Remove-Item -LiteralPath (Join-Path $verificationSource ('src\' + $name)) -ErrorAction SilentlyContinue
        }
        Remove-Item -LiteralPath (Join-Path $verificationSource 'makefile') -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath (Join-Path $verificationSource 'src') -ErrorAction SilentlyContinue
        Remove-Item -LiteralPath $verificationSource -ErrorAction SilentlyContinue
    }
    $env:Path = $previousPath
    $env:OS = $previousOS
    $env:GIT_CEILING_DIRECTORIES = $previousGitCeiling
}
