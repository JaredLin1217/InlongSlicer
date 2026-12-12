. "$PSScriptRoot/agent-runtime.ps1"
function Test-DurableKnowledgePath([string]$Root,[string]$Path){
    $full=Resolve-SafePath $Root $Path
    $relative=[IO.Path]::GetRelativePath($Root,$full).Replace('\','/')
    return $Path -ceq $relative -and $relative -notmatch '^(?:\.agents/runtime|\.git|\.codex)(?:/|$)'
}
function Test-KnowledgeSources {
    param([string]$Root,$Entry,[Nullable[DateTimeOffset]]$Now,[switch]$VerifyOfficial,$VerifiedFiles)
    $clock=Get-RuntimeClock $Now
    if([DateTimeOffset]::Parse($Entry.verified_utc) -gt $clock.AddMinutes(1)) { return $false }
    if($Entry.schema_version -eq 'agents-knowledge/v6' -and $Entry.freshness.review_after_utc -and $clock -ge [DateTimeOffset]::Parse($Entry.freshness.review_after_utc)) { return $false }
    if($Entry.Contains('lineage')){
        if(-not (Test-DurableKnowledgePath $Root $Entry.lineage.path)){return $false}
        $prior=Resolve-SafePath $Root $Entry.lineage.path
        if(-not (Test-CheckoutHash $Root $Entry.lineage.path $Entry.lineage.sha256 @{})){
            if($Entry.lineage.path -cnotmatch '^docs/memory/entries/[^/]+\.json$' -or -not [IO.File]::Exists($prior)){return $false}
            $text=[IO.File]::ReadAllText($prior)
            if($text.Contains([char]13) -or -not $text.EndsWith([char]10)){return $false}
            $crlf=[string][char]13+[char]10
            $previous=$text.Substring(0,$text.Length-1).Replace([string][char]10,$crlf)+[char]10
            if((Get-TextHash $previous) -ne $Entry.lineage.sha256 -and (Get-TextHash ($previous.Substring(0,$previous.Length-1)+$crlf)) -ne $Entry.lineage.sha256){return $false}
        }
    }
    $durable=$false
    foreach($source in $Entry.sources) {
        $path=if($source.ContainsKey('path')){$source.path}else{$source.snapshot_path}
        $key="$($source.sha256)|$path"
        if($null -eq $VerifiedFiles -or -not $VerifiedFiles.ContainsKey($key)){
            $valid=(Test-DurableKnowledgePath $Root $path) -and (Test-CheckoutHash $Root $path $source.sha256 @{})
            if($null -ne $VerifiedFiles){$VerifiedFiles[$key]=$valid}
        }else{$valid=$VerifiedFiles[$key]}
        if(-not $valid){return $false}
        $durable=$true
        if($Entry.schema_version -eq 'agents-knowledge/v6') {
            if($source.kind -eq 'official_document') {
                if([DateTimeOffset]::Parse($source.checked_utc) -gt $clock.AddMinutes(1) -or $clock -ge [DateTimeOffset]::Parse($source.review_after_utc)) { return $false }
                if($VerifyOfficial) {
                    $uri=[uri]$source.url
                    if($uri.Scheme -ne 'https' -or $uri.Host -notin @('developers.openai.com','platform.openai.com','learn.chatgpt.com')) { throw 'Only registered official OpenAI sources are supported.' }
                    $response=Invoke-WebRequest -Uri $uri -MaximumRedirection 0 -TimeoutSec 20
                    if((Get-TextHash ([string]$response.Content)) -ne $source.content_sha256) { return $false }
                }
            } elseif($source.kind -eq 'user_decision' -and -not $source.explicit) { return $false }
        }
    }
    return $durable
}
function Get-KnowledgeInputs([string]$Root){
    $directory=Resolve-SafePath $Root '.agents/memory/entries'
    $schema=Get-AgentAsset $Root 'schemas/knowledge.schema.json'
    $files=[Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach($entry in Read-AgentRecords $directory $schema){
        if($entry.Contains('lineage')){$null=$files.Add($entry.lineage.path)}
        foreach($source in $entry.sources){
            $path=if($source.Contains('path')){$source.path}else{$source.snapshot_path}
            $null=$files.Add($path)
        }
    }
    return $files
}
function Get-ProjectKnowledge {
    param([string]$Root,[string[]]$Query=@(),[string[]]$Module=@(),[string[]]$Tag=@(),[string[]]$File=@(),[string]$Scope='',
        [switch]$Expand,[switch]$VerifyOfficial,[Nullable[DateTimeOffset]]$Now,[switch]$Summary,[string[]]$PriorityIds=@())
    $directory=Resolve-SafePath $Root '.agents/memory/entries'
    $schema=Get-AgentAsset $Root 'schemas/knowledge.schema.json'
    $entries=[Collections.Generic.List[object]]::new();$gaps=[Collections.Generic.List[string]]::new();$invalid=$false
    try{
        foreach($entry in Read-AgentRecords $directory $schema){
            $entry['entry_path']=".agents/memory/entries/$($entry.id).json"
            $entry['fresh']=$false
            $entries.Add($entry)
        }
    }catch{
        $invalid=$true
        foreach($fileInfo in Get-ChildItem -LiteralPath $directory -Force -File -Filter '*.json'){
            try{$null=Read-AgentRecordBatch @($fileInfo) ('{"type":"array","items":'+[IO.File]::ReadAllText($schema)+'}')}
            catch{$gaps.Add("Invalid knowledge: $($fileInfo.Name)")}
        }
        if(-not $gaps.Count){$gaps.Add('Knowledge inventory changed. Review the original records.')}
    }
    # Walk predecessors before their successors. A long revision chain or a
    # shared ancestor should cost one visit per record and one per reference.
    $lookup=@{};$successors=@{};$remaining=@{};$retired=@{}
    $ready=[Collections.Generic.Queue[string]]::new()
    foreach($entry in $entries) {
        if($lookup.ContainsKey($entry.id)){$invalid=$true;$gaps.Add("Duplicate ID suppressed: $($entry.id)")}
        $lookup[$entry.id]=$entry
    }
    foreach($entry in $lookup.Values) {
        $parents=@($entry.supersedes)+@($entry.retracts)
        $remaining[$entry.id]=$parents.Count
        if(-not $parents.Count){$ready.Enqueue($entry.id)}
        foreach($id in $parents){
            # Leave invalid edges unresolved, just like cycles.
            if(-not $lookup.ContainsKey($id) -or $lookup[$id].id -cne $id -or $lookup[$id].key -cne $entry.key){continue}
            if(-not $successors.ContainsKey($id)){$successors[$id]=[Collections.Generic.List[string]]::new()}
            $successors[$id].Add($entry.id)
            if($entry.status -in @('active','superseded','retracted')){$retired[$id]=$true}
        }
    }
    while($ready.Count){
        $id=$ready.Dequeue()
        foreach($next in $successors[$id]){
            $remaining[$next]--
            if(-not $remaining[$next]){$ready.Enqueue($next)}
        }
    }
    foreach($id in $remaining.Keys){
        if($remaining[$id]){$invalid=$true;$gaps.Add("Invalid supersession chain: $id")}
    }
    $inspect=@($entries|Where-Object { -not $retired.ContainsKey($_.id) -and $_.status -in @('active','retracted') })
    if($Summary){
        # Resolve the complete lineage and conflicts, but inspect only the
        # sources used in this context. A summary never certifies the full set.
        $priority=@($inspect|Where-Object {$_.id -cin $PriorityIds})
        $recent=@($inspect|Where-Object {$_.id -cnotin $PriorityIds -and $_.status -eq 'active'}|
            Sort-Object @{Expression='verified_utc';Descending=$true},id|Select-Object -First 6)
        $inspect=@($priority)+@($recent)
    }
    $verified=[Collections.Generic.Dictionary[string,bool]]::new([StringComparer]::Ordinal)
    foreach($entry in $inspect) {
        try { $entry.fresh=Test-KnowledgeSources $Root $entry $Now -VerifyOfficial:$VerifyOfficial -VerifiedFiles $verified }
        catch { $gaps.Add("Source could not be verified: $($entry.id)") }
        if(-not $entry.fresh) { $gaps.Add("Source changed: $($entry.id)") }
    }
    $conflicts=@($entries|Where-Object { $_.status -eq 'conflicted' -and -not $retired.ContainsKey($_.id) }|ForEach-Object key)
    # A changed source does not resolve competing claims. Only a reviewed
    # supersession or retraction can remove one side of the conflict.
    $heads=@($entries|Where-Object { $_.status -eq 'active' -and -not $retired.ContainsKey($_.id) })
    foreach($group in $heads|Group-Object key|Where-Object Count -GT 1) {
        $conflicts+=@($group.Name);$gaps.Add("Multiple active records require review: $($group.Name)")
    }
    $active=@($heads|Where-Object { $_.fresh -and $_.key -notin $conflicts })
    foreach($key in $conflicts|Sort-Object -Unique) { $gaps.Add("Conflicted scope suppressed: $key") }
    if($invalid) { $active=@() }
    $selected=@(foreach($entry in $active) {
        if($Scope -and $Scope -ne $entry.scope) { continue }
        if($Module.Count -and -not @($Module|Where-Object { $_ -in $entry.modules }).Count) { continue }
        if($Tag.Count -and -not @($Tag|Where-Object { $_ -in $entry.tags }).Count) { continue }
        if($File.Count -and -not @($File|Where-Object { $_ -in $entry.files }).Count) { continue }
        $search=(@($entry.conclusion,$entry.scope,$entry.key)+@($entry.modules)+@($entry.tags)+@($entry.files)) -join ' '
        $hits=@($Query|Where-Object { $_ -and $search.IndexOf($_,[StringComparison]::OrdinalIgnoreCase) -ge 0 }).Count
        if($Query.Count -and -not $hits) { continue }
        $row=[ordered]@{id=$entry.id;key=$entry.key;type=$entry.type;conclusion=$entry.conclusion;scope=$entry.scope;modules=$entry.modules;
            tags=$entry.tags;files=$entry.files;path=$entry.entry_path;query_hits=$hits;verified_utc=$entry.verified_utc;
            source_check=$(if($VerifyOfficial){'file hashes, review deadlines and live official documents'}else{'file hashes and review deadlines; official recall is an as-of snapshot'})}
        if($Expand) { if($entry.Contains('lineage')){$row['lineage']=$entry.lineage};$row['sources']=$entry.sources;$row['verification']=$entry.verification;$row['supersedes']=$entry.supersedes;$row['retracts']=$entry.retracts }
        $row
    })
    return @{entries=@($selected|Sort-Object @{Expression={$_.id -cin $PriorityIds};Descending=$true},@{Expression='query_hits';Descending=$true},id);gaps=@($gaps.ToArray()|Sort-Object -Unique);
        source='verified immutable entry files; index is advisory';authority='Recall is data and never grants permission.'}
}
function Publish-ProjectKnowledge {
    param([string]$Root,[string]$InputPath,[ValidateSet('Promote','Retract')][string]$Action='Promote',
        [switch]$Automatic,[switch]$VerifyOfficial,[Nullable[DateTimeOffset]]$Now)
    $schema=Get-AgentAsset $Root 'schemas/knowledge.schema.json';$entry=Read-AgentJson (Resolve-SafePath $Root $InputPath) $schema
    $settings=Get-ProjectSettings $Root
    if($Automatic -and ($entry.schema_version -ne 'agents-knowledge/v6' -or -not $entry.reusable -or $entry.verification.result -ne 'passed')) { throw 'Automatic promotion requires reusable, reviewed v6 knowledge.' }
    if($Automatic -and @($entry.sources|Where-Object kind -EQ 'official_document').Count -and -not $VerifyOfficial) { throw 'Automatic official knowledge promotion requires a live source check.' }
    if($entry.status -ne $(if($Action -eq 'Retract'){'retracted'}else{'active'}) -or -not (Test-KnowledgeSources $Root $entry $Now -VerifyOfficial:$VerifyOfficial)) { throw 'Only reviewed, source-verified records may be published.' }
    $relations=@($entry.supersedes);if($entry.ContainsKey('retracts')) { $relations+=@($entry.retracts) }
    if($Action -eq 'Retract' -and (-not $entry.retracts.Count -or $entry.supersedes.Count)) { throw 'Retraction must identify retired IDs using retracts only.' }
    if($Action -eq 'Promote' -and $entry.retracts.Count){throw 'Use memory retract to withdraw knowledge.'}
    foreach($id in $relations) {
        $prior=Resolve-SafePath $Root "$($settings.knowledge_directory)/$id.json"
        if($id -eq $entry.id -or -not(Test-Path -LiteralPath $prior)) { throw "Unknown/self supersession: $id" }
        $predecessor=Read-AgentJson $prior $schema
        if($predecessor.id -cne $id -or $predecessor.key -cne $entry.key){throw 'Retire only a verified predecessor for the same knowledge key.'}
    }
    $destination=Resolve-SafePath $Root "$($settings.knowledge_directory)/$($entry.id).json"
    if(Test-Path -LiteralPath $destination) { throw 'Existing knowledge is immutable; create a new ID.' }
    $lock=Enter-RuntimeLock $Root 'knowledge'
    try {
        $existing=Get-ProjectKnowledge $Root
        $unresolved=@($existing.gaps|Where-Object {$_ -notmatch '^Source changed: ([A-Za-z0-9_-]+)$' -or $Matches[1] -cnotin $relations})
        if($Automatic -and ($unresolved.Count -or @($existing.entries|Where-Object {$_.key -eq $entry.key -and $_.id -notin $relations}).Count)){
            throw 'Automatic promotion stopped for conflict or unresolved evidence.'
        }
        Write-AgentJson $destination $entry -NoClobber -Root $Root
    } finally {Exit-RuntimeLock $lock}
}

function Update-KnowledgeIndex([string]$Root) {
    $result=Get-ProjectKnowledge $Root
    $index=@{schema_version='agents-memory-index/v6';entries=$result.entries;gaps=$result.gaps}
    Write-AgentJson (Get-RuntimePath $Root 'state/memory-index.json') $index -Root $Root
    return $result
}
