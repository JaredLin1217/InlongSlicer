#requires -Version 7.4
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Resolve-SafePath {
    param([string]$Root, [string]$Path)
    $rootFull = [IO.Path]::GetFullPath($Root).TrimEnd('/','\')
    if ([string]::IsNullOrWhiteSpace($Path) -or [IO.Path]::IsPathRooted($Path) -or
        $Path -match '(^|[\\/])\.\.([\\/]|$)|:|[\x00-\x1F]') { throw "Unsafe relative path: $Path" }
    foreach($part in ($Path -split '[\\/]')) {
        if($part -eq '.') { continue }
        if($part -ne $part.TrimEnd(' ','.') -or $part -match '^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])(?:\.|$)') {
            throw "Unsafe Windows path component: $Path"
        }
    }
    $full = [IO.Path]::GetFullPath([IO.Path]::Combine($rootFull, $Path))
    if (-not $full.StartsWith($rootFull + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Path escapes root: $Path"
    }
    $cursor = $full
    while ($cursor -and $cursor.Length -ge $rootFull.Length) {
        if ([IO.File]::Exists($cursor) -or [IO.Directory]::Exists($cursor) -or [IO.FileInfo]::new($cursor).LinkTarget) {
            if ([IO.File]::GetAttributes($cursor) -band [IO.FileAttributes]::ReparsePoint) {
                throw "Linked paths are not supported: $Path"
            }
        }
        $cursor = [IO.Path]::GetDirectoryName($cursor)
    }
    return $full
}
function Get-AgentRoot {
    param([string]$Start = (Get-Location).Path)
    $dir = [IO.Path]::GetFullPath($Start)
    while ($dir) {
        if ((Test-Path -LiteralPath (Join-Path $dir 'agents.json')) -or
            (Test-Path -LiteralPath (Join-Path $dir '.agents/managed.json'))) { return $dir }
        $dir = Split-Path -Parent $dir
    }
    throw 'No Provider or Consumer root found.'
}
function Read-AgentJson {
    param([string]$Path, [string]$SchemaPath)
    $text = [IO.File]::ReadAllText($Path)
    if ($SchemaPath -and -not (Test-Json -Json $text -SchemaFile $SchemaPath -ErrorAction Stop)) {
        throw "Schema validation failed: $Path"
    }
    return ConvertFrom-AgentJson $text
}
function Read-AgentRecordBatch([IO.FileInfo[]]$Files,[string]$ArraySchema){
    # Parse one complete object per file before joining for schema validation.
    # Never cache the result across commands or read through directory links.
    $texts=[Collections.Generic.List[string]]::new()
    foreach($file in $Files){
        if($file.Attributes -band [IO.FileAttributes]::ReparsePoint){throw "Linked record: $($file.Name)"}
        $text=[IO.File]::ReadAllText($file.FullName)
        $document=[Text.Json.JsonDocument]::Parse($text,[Text.Json.JsonDocumentOptions]::new())
        try{
            if($document.RootElement.GetProperty('id').GetString() -cne $file.BaseName){throw "Record identity mismatch: $($file.Name)"}
        }finally{$document.Dispose()}
        $texts.Add($text)
    }
    if($texts.Count){
        $json='['+($texts -join ',')+']'
        if(-not (Test-Json -Json $json -Schema $ArraySchema -ErrorAction Stop)){throw 'Invalid record batch.'}
        foreach($record in (ConvertFrom-AgentJson $json)){$record}
    }
}
function Read-AgentRecords([string]$Directory,[string]$Schema){
    if(-not [IO.Directory]::Exists($Directory)){return}
    $batch=[Collections.Generic.List[IO.FileInfo]]::new()
    $contract='{"type":"array","items":'+[IO.File]::ReadAllText($Schema)+'}'
    $bytes=0
    foreach($file in [IO.DirectoryInfo]::new($Directory).EnumerateFiles('*.json')){
        $batch.Add($file);$bytes+=$file.Length
        if($batch.Count -ge 128 -or $bytes -ge 1048576){
            Read-AgentRecordBatch $batch.ToArray() $contract
            $batch.Clear();$bytes=0
        }
    }
    if($batch.Count){Read-AgentRecordBatch $batch.ToArray() $contract}
}
function ConvertFrom-AgentJson([string]$Text){
    if($PSVersionTable.PSVersion -lt [version]'7.5'){
        # Preserve exact timestamp strings on hosts predating ConvertFrom-Json -DateKind.
        $reader=[Newtonsoft.Json.JsonTextReader]::new([IO.StringReader]::new($Text))
        $reader.DateParseHandling=[Newtonsoft.Json.DateParseHandling]::None
        try{return ConvertFrom-AgentToken ([Newtonsoft.Json.Linq.JToken]::ReadFrom($reader))}
        finally{$reader.Close()}
    }
    $options=@{InputObject=$text;AsHashtable=$true;Depth=80;ErrorAction='Stop'}
    if($PSVersionTable.PSVersion -ge [version]'7.5') { $options.DateKind='String' }
    return ConvertFrom-Json @options
}
function ConvertFrom-AgentToken($Token){
    if($Token -is [Newtonsoft.Json.Linq.JObject]){
        $data=[System.Management.Automation.OrderedHashtable]::new()
        foreach($p in $Token.Properties()){$data[$p.Name]=ConvertFrom-AgentToken $p.Value}
        return $data
    }
    if($Token -is [Newtonsoft.Json.Linq.JArray]){
        $data=[Collections.Generic.List[object]]::new()
        foreach($item in $Token){$data.Add((ConvertFrom-AgentToken $item))}
        return ,$data.ToArray()
    }
    return $Token.Value
}
function Write-AgentJson {
    param([string]$Path, $Value, [switch]$NoClobber, [string]$Root,[byte[]]$Bytes)
    $Path = [IO.Path]::GetFullPath($Path)
    if (-not $Root) {
        if ($Path.Replace('\','/') -match '^(.*)/\.agents/runtime/') { $Root=$Matches[1] }
        else { try { $Root=Get-AgentRoot (Split-Path -Parent $Path) } catch { $Root=Get-AgentRoot } }
    }
    $Root=[IO.Path]::GetFullPath($Root)
    $relative=[IO.Path]::GetRelativePath($Root,$Path).Replace('\','/')
    $null=Resolve-SafePath $Root $relative
    $stageRoot=Resolve-SafePath $Root '.agents/runtime/state/v6/staging'
    $journalRoot=Resolve-SafePath $Root '.agents/runtime/ledger/v6/writes'
    [IO.Directory]::CreateDirectory($stageRoot) | Out-Null
    [IO.Directory]::CreateDirectory($journalRoot) | Out-Null
    $id=[guid]::NewGuid().ToString('N')
    $temp=Resolve-SafePath $Root ".agents/runtime/state/v6/staging/$id.tmp"
    $text=(($Value | ConvertTo-Json -Depth 80).Replace("`r`n","`n") + "`n")
    $raw=$PSBoundParameters.ContainsKey('Bytes')
    $digest=if($raw){[Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($Bytes)).ToLowerInvariant()}else{Get-TextHash $text}
    # Immutable, flushed journal frames bootstrap atomic writes without recursively staging the journal itself.
    $start=@{schema_version='agents-write/v6';id=$id;phase='started';destination=$relative;
        staging=".agents/runtime/state/v6/staging/$id.tmp";sha256=$digest;utc=[DateTimeOffset]::UtcNow.ToString('o')}
    Write-AgentJournalFrame (Join-Path $journalRoot "$id.start.json") $start
    $outcome='failed'
    try {
        [IO.Directory]::CreateDirectory((Split-Path -Parent $Path)) | Out-Null
        if($raw) { [IO.File]::WriteAllBytes($temp,$Bytes) }
        else { [IO.File]::WriteAllText($temp, $text, [Text.UTF8Encoding]::new($false)) }
        [IO.File]::Move($temp, $Path, -not $NoClobber)
        $outcome='committed'
    } finally {
        if (Test-Path -LiteralPath $temp) { $null=Resolve-SafePath $Root $start.staging; Remove-Item -LiteralPath $temp }
        Write-AgentJournalFrame (Join-Path $journalRoot "$id.end.json") @{
            schema_version='agents-write/v6';id=$id;phase=$outcome;destination=$relative;sha256=$digest;
            staging_removed=$true;utc=[DateTimeOffset]::UtcNow.ToString('o')}
    }
}
function Write-AgentJournalFrame {
    param([string]$Path,$Value)
    $stream=[IO.File]::Open($Path,[IO.FileMode]::CreateNew,[IO.FileAccess]::Write,[IO.FileShare]::Read)
    try {
        $bytes=[Text.Encoding]::UTF8.GetBytes((($Value|ConvertTo-Json -Depth 80 -Compress)+"`n"))
        $stream.Write($bytes,0,$bytes.Length); $stream.Flush($true)
    } finally { $stream.Dispose() }
}
function Get-AgentHash {
    param([string]$Path)
    if ([IO.Directory]::Exists($Path)) { throw "File expected: $Path" }
    if (-not [IO.File]::Exists($Path)) { return 'missing' }
    $stream=[IO.File]::OpenRead($Path)
    try { return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream)).ToLowerInvariant() }
    finally { $stream.Dispose() }
}
function Get-TextHash {
    param([string]$Text)
    return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($Text))).ToLowerInvariant()
}
function Get-CheckoutTextHash([string]$Root,[string]$Path,[hashtable]$Cache){
    # An alternate line ending is valid only for a tracked, regular text file
    # whose LF bytes match the stage-zero Git blob. Preserve every other byte.
    if(-not $Cache.ContainsKey('textIndex')){
        $Cache.textIndex=[Collections.Generic.Dictionary[string,string]]::new([StringComparer]::Ordinal)
        $paths=if($Cache['paths']){$Cache.paths}else{$Path}
        foreach($line in Invoke-AgentGit $Root (@('--literal-pathspecs','ls-files','--stage','--eol','--')+@($paths))){
            if($line -cmatch '^100(?:644|755) ([a-f0-9]{40}(?:[a-f0-9]{24})?) 0\ti/lf\s+w/(?:crlf|lf)\s+attr/[^\t]*\t(.+)$'){
                $Cache.textIndex[$Matches[2]]=$Matches[1]
            }
        }
    }
    if(-not $Cache.textIndex.ContainsKey($Path)){return}
    $file=Resolve-SafePath $Root $Path
    if(-not [IO.File]::Exists($file)){return}
    $raw=[Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($file))
    if($raw.Contains([char]0) -or $raw -match '\r(?!\n)'){return}
    $crlf=[string][char]13+[char]10
    $lf=$raw.Replace($crlf,[string][char]10)
    $windows=$lf.Replace([string][char]10,$crlf)
    if(-not $raw.Equals($lf) -and -not $raw.Equals($windows)){return}
    $index=$Cache.textIndex[$Path]
    $blob=[Text.Encoding]::Latin1.GetBytes("blob $($lf.Length)"+[char]0+$lf)
    $id=if($index.Length -eq 40){[Convert]::ToHexString([Security.Cryptography.SHA1]::HashData($blob))}else{Get-BytesHash $blob}
    if($id -ne $index){return}
    $alternate=if($raw.Equals($lf)){$windows}else{$lf}
    return Get-BytesHash ([Text.Encoding]::Latin1.GetBytes($alternate))
}
function Test-CheckoutHash([string]$Root,[string]$Path,[string]$Expected,[hashtable]$Cache){
    $hash=Get-AgentHash (Resolve-SafePath $Root $Path)
    if($hash -ceq $Expected){return $true}
    return $hash -ne 'missing' -and (Get-CheckoutTextHash $Root $Path $Cache) -ceq $Expected
}
function ConvertTo-AgentCanonicalValue($Value) {
    if($Value -is [Collections.IDictionary]) {
        $ordered=[ordered]@{};$keys=[string[]]@($Value.Keys);[Array]::Sort($keys,[StringComparer]::Ordinal)
        foreach($key in $keys) { $ordered[$key]=ConvertTo-AgentCanonicalValue $Value[$key] }
        return $ordered
    }
    if($Value -is [Collections.IEnumerable] -and $Value -isnot [string]) {
        $items=@(foreach($item in $Value) { ConvertTo-AgentCanonicalValue $item })
        return ,$items
    }
    return $Value
}
function ConvertTo-AgentCanonicalJson($Value) {
    return ConvertTo-Json -InputObject (ConvertTo-AgentCanonicalValue $Value) -Depth 80 -Compress
}
function Get-AgentIds($Items) { foreach($item in $Items) { $item.id } }
function Invoke-AgentGit {
    param([string]$Root, [string[]]$Arguments)
    # A hidden Windows process can use a legacy console code page even when
    # Git emits UTF-8. Decode the pipes directly, without changing the console.
    $info=[Diagnostics.ProcessStartInfo]::new('git')
    $info.UseShellExecute=$false
    $info.CreateNoWindow=$true
    $info.RedirectStandardOutput=$true
    $info.RedirectStandardError=$true
    $info.StandardOutputEncoding=[Text.UTF8Encoding]::new($false,$true)
    $info.StandardErrorEncoding=[Text.UTF8Encoding]::new($false)
    foreach($arg in @('-c','core.quotepath=false','-c','core.longpaths=true','-C',$Root)+$Arguments){
        $info.ArgumentList.Add($arg)
    }
    $process=[Diagnostics.Process]::Start($info)
    try{
        $stdout=$process.StandardOutput.ReadToEndAsync()
        $stderr=$process.StandardError.ReadToEndAsync()
        $process.WaitForExit()
        $data=$stdout.GetAwaiter().GetResult()
        $diagnostics=$stderr.GetAwaiter().GetResult()
        if($process.ExitCode -ne 0){throw "git $($Arguments -join ' ') failed: $diagnostics$data"}
        if($data.Length){return ($data.TrimEnd([char]13,[char]10) -split '\r?\n')}
    }finally{$process.Dispose()}
}
function Get-AgentFiles {
    param([string]$Root)
    return @(Invoke-AgentGit $Root @('ls-files','--cached','--others','--exclude-standard') |
        Sort-Object -Unique | Where-Object { Test-Path -LiteralPath (Resolve-SafePath $Root $_) -PathType Leaf })
}
function Get-SourceDigest {
    param([string]$Root, [string[]]$Paths)
    $sorted=[string[]]@($Paths | Select-Object -Unique)
    [Array]::Sort($sorted,[StringComparer]::Ordinal)
    $records = @($sorted | ForEach-Object {
        $file=Resolve-SafePath $Root $_
        $hash=Get-AgentHash $file
        # Git stores historical JSON with LF even for the original mixed Windows checkout.
        if($hash -ne 'missing' -and $_ -cmatch '^docs/memory/entries/[^/]+\.json$'){
            $hash=Get-TextHash ([IO.File]::ReadAllText($file).Replace(([string][char]13+[char]10),[string][char]10))
        }
        "$_|$hash"
    })
    return Get-TextHash ($records -join "`n")
}

function Get-AgentAsset([string]$Root,[string]$Source) {
    if(Test-Path -LiteralPath (Join-Path $Root '.agents/managed.json')) {
        return Resolve-SafePath $Root ".agents/$Source"
    }
    return Resolve-SafePath $Root $Source
}
function Assert-ProjectChecks([string]$Root,$Checks){
    foreach($check in $Checks){
        $path=Resolve-SafePath $Root ($check.path.Replace('\','/'))
        $check.path=[IO.Path]::GetRelativePath($Root,$path).Replace('\','/')
        if($check.path -match '^(?:\.git|\.agents/runtime)(?:/|$)' -or -not [IO.File]::Exists($path)){
            throw "Missing or temporary project check: $($check.path)"
        }
        if($check.Contains('paths')){
            foreach($pattern in $check.paths){
                if([string]::IsNullOrWhiteSpace($pattern)){throw "Empty project selector: $($check.path)"}
                $null='' -like $pattern
            }
        }
    }
}
function Get-ProjectSettings([string]$Root) {
    $checks=@()
    $config=Resolve-SafePath $Root '.agents/config.json'
    if(Test-Path -LiteralPath $config) {
        $settings=Read-AgentJson $config (Get-AgentAsset $Root 'schemas/config.schema.json')
        $checks=@($settings.consumer_checks)
        Assert-ProjectChecks $Root $checks
    }elseif(Test-Path -LiteralPath (Resolve-SafePath $Root '.agents/managed.json')){
        throw 'Missing .agents/config.json. Restore the reviewed project checks before validating or upgrading.'
    }
    return @{knowledge_directory='.agents/memory/entries';runtime_directory='.agents/runtime';consumer_checks=$checks}
}
function Get-AgentRole([string]$Root) {
    if(Test-Path -LiteralPath (Resolve-SafePath $Root '.agents/managed.json')) { return 'Consumer' }
    if(Test-Path -LiteralPath (Resolve-SafePath $Root 'plugin.json')) { return 'Plugin' }
    if(Test-Path -LiteralPath (Resolve-SafePath $Root 'agents.json')) { return 'Provider' }
    throw 'No supported project. Use the installed plugin to preview deployment.'
}
function Get-AgentVersion([string]$Root) {
    if((Get-AgentRole $Root) -eq 'Consumer') {
        return (Read-AgentJson (Resolve-SafePath $Root '.agents/managed.json') (Get-AgentAsset $Root 'schemas/managed.schema.json')).version
    }
    return (Read-AgentJson (Resolve-SafePath $Root 'agents.json') (Get-AgentAsset $Root 'schemas/project.schema.json')).version
}
function Get-AgentIdentity([string]$Root) {
    if(-not [IO.Directory]::Exists($Root)) {throw 'Project must be an existing directory.'}
    $current=[IO.DirectoryInfo]::new([IO.Path]::GetFullPath($Root))
    while($current) {
        if($current.Attributes -band [IO.FileAttributes]::ReparsePoint) {throw 'Linked project path.'}
        $current=$current.Parent
    }
    $gitRoot=[string](Invoke-AgentGit $Root @('rev-parse','--show-toplevel'))
    $comparison=if($IsWindows){[StringComparison]::OrdinalIgnoreCase}else{[StringComparison]::Ordinal}
    if(-not [string]::Equals([IO.Path]::GetFullPath($gitRoot),[IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($Root)),$comparison)) {
        throw 'Target must be the Git worktree root.'
    }
    $head='unborn'
    try {$head=[string](Invoke-AgentGit $Root @('rev-parse','--verify','HEAD'))} catch {
        if(@(Invoke-AgentGit $Root @('rev-list','--all','--max-count=1')).Count){throw}
    }
    return [ordered]@{root=[IO.Path]::GetFullPath($Root);head=$head;index=(Get-TextHash ((Invoke-AgentGit $Root @('ls-files','--stage')) -join '|'))}
}
function Get-BytesHash([byte[]]$Bytes) {
    return [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($Bytes)).ToLowerInvariant()
}
function Get-JsonBytes($Data) {
    return ,([Text.Encoding]::UTF8.GetBytes((ConvertTo-AgentCanonicalJson $Data)+[char]10))
}
function Test-AgentAccess([string]$Root) {
    $dir=if([IO.Directory]::Exists((Join-Path $Root '.agents'))){Resolve-SafePath $Root '.agents'}else{$Root}
    if($IsWindows) {
        $identity=[Security.Principal.WindowsIdentity]::GetCurrent()
        $sids=@($identity.User.Value)+@($identity.Groups.Value)
        $allowed=$false
        foreach($rule in (Get-Acl -LiteralPath $dir).GetAccessRules($true,$true,[Security.Principal.SecurityIdentifier])) {
            if($rule.IdentityReference.Value -notin $sids -or ($rule.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly)){continue}
            if([int]$rule.FileSystemRights -band 2) {
                if($rule.AccessControlType -eq 'Deny'){return $false}
                $allowed=$true
            }
        }
        return $allowed
    }
    & /bin/test -w $dir
    return ($LASTEXITCODE -eq 0)
}
