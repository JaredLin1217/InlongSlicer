. "$PSScriptRoot/agent-core.ps1"

function Get-RuntimeClock([Nullable[DateTimeOffset]]$Now) {
    if($null -ne $Now) { return $Now.ToUniversalTime() }
    return [DateTimeOffset]::UtcNow
}
function Get-RuntimePath([string]$Root,[string]$Path) {
    if($Path -match '^(ledger|state)(/|$)') { $Path=$Path -replace '^(ledger|state)', '$1/v6' }
    return Resolve-SafePath $Root ".agents/runtime/$Path"
}
function Assert-RuntimeId([string]$Id) {
    if($Id -notmatch '^[A-Za-z0-9_-]+$') { throw 'Invalid runtime ID.' }
}
function Get-RuntimePolicy([string]$Root) {
    $policy=Read-AgentJson (Join-Path $PSScriptRoot '../docs/agents/runtime-policy.json') (Join-Path $PSScriptRoot '../schemas/runtime-policy.schema.json')
    return $policy
}
function Enter-RuntimeLock([string]$Root,[string]$Name='runtime') {
    Assert-RuntimeId $Name
    $path=Get-RuntimePath $Root "state/locks/$Name.lock"
    [IO.Directory]::CreateDirectory((Split-Path -Parent $path))|Out-Null
    $stream=[IO.File]::Open($path,[IO.FileMode]::CreateNew,[IO.FileAccess]::ReadWrite,[IO.FileShare]::None)
    $owner=@{pid=$PID;process_start_utc=(Get-Process -Id $PID).StartTime.ToUniversalTime().ToString('o');nonce=[guid]::NewGuid().ToString('N')}
    $bytes=[Text.Encoding]::UTF8.GetBytes(($owner|ConvertTo-Json -Compress));$stream.Write($bytes);$stream.Flush($true)
    return @{stream=$stream;path=$path}
}
function Exit-RuntimeLock($Lock) {
    $Lock.stream.Dispose(); Remove-Item -LiteralPath $Lock.path
}
function Assert-RuntimeLock([string]$Root,$Lock) {
    if($Lock.path -cne (Get-RuntimePath $Root 'state/locks/runtime.lock') -or
       -not $Lock.stream.CanWrite -or $Lock.stream.Name -cne $Lock.path) { throw 'Invalid runtime lock.' }
}
function Get-RuntimeFootprint([string]$Root,[string]$Path,[switch]$PathsOnly) {
    $full=Resolve-SafePath $Root $Path
    if(-not(Test-Path -LiteralPath $full)) { throw "Missing artifact: $Path" }
    $records=[Collections.Generic.List[object]]::new()
    $pending=[Collections.Generic.Stack[string]]::new();$pending.Push($full)
    while($pending.Count) {
        $current=$pending.Pop();$attributes=[IO.File]::GetAttributes($current)
        $relative=[IO.Path]::GetRelativePath($Root,$current).Replace('\','/')
        if($attributes -band [IO.FileAttributes]::ReparsePoint) { throw "Linked artifact content: $relative" }
        if($attributes -band [IO.FileAttributes]::Directory) {
            $records.Add([ordered]@{path=$relative;kind='directory';sha256=''})
            foreach($child in [IO.Directory]::EnumerateFileSystemEntries($current)) { $pending.Push($child) }
        } else { $records.Add([ordered]@{path=$relative;kind='file';sha256=$(if($PathsOnly){''}else{Get-AgentHash $current})}) }
    }
    if($PathsOnly){return @{items=$records.ToArray()}}
    $items=@($records.ToArray()|Sort-Object { $_.path })
    return @{items=$items;digest=(Get-TextHash ($items|ConvertTo-Json -Depth 8 -Compress))}
}
function Test-RuntimeArtifactFootprint($Entry,$Footprint) {
    if($Entry.sha256 -eq $Footprint.digest) {
        if($Entry.schema_version -eq 'agents-artifact/v6'){
            return (ConvertTo-AgentCanonicalJson $Entry.items) -ceq (ConvertTo-AgentCanonicalJson $Footprint.items)
        }
        return $true
    }
    return $false
}
function Read-RuntimeArtifacts([string]$Root,[hashtable]$Runs=@{}) {
    $directory=Get-RuntimePath $Root 'ledger/artifacts'
    if(-not(Test-Path -LiteralPath $directory)) { return @() }
    $records=@(Read-AgentRecords $directory "$PSScriptRoot/../schemas/runtime-artifact.schema.json")
    if(@($records|Group-Object id|Where-Object Count -GT 1).Count) { throw 'Duplicate artifact IDs.' }
    foreach($entry in $records) {
        if($entry.path -notlike ".agents/runtime/runs/$($entry.run_id)/*") { throw 'Artifact outside its run.' }
        $full=Resolve-SafePath $Root $entry.path
        if([IO.Path]::GetRelativePath($Root,$full).Replace('\','/') -cne $entry.path){throw 'Noncanonical artifact path.'}
        if(-not $runs.ContainsKey($entry.run_id)){$runs[$entry.run_id]=Read-AgentJson (Get-RuntimePath $Root "ledger/runs/$($entry.run_id).json")}
        $run=$runs[$entry.run_id]
        if($run.schema_version -cne 'agents-run/v6' -or $run.id -cne $entry.run_id -or $run.path -cne ".agents/runtime/runs/$($entry.run_id)"){throw 'Missing run ownership.'}
    }
    $paths=@{}
    $membership=@{}
    foreach($entry in $records){$membership[$entry.id]=$entry}
    foreach($entry in $records){
        $run=$runs[$entry.run_id]
        if($run.Contains('artifact_ids') -and $entry.id -cnotin $run.artifact_ids){throw 'Artifact missing from run membership.'}
        foreach($dep in $entry.dependencies){
            if(-not $membership.ContainsKey($dep) -or ($entry.status -ne 'deleted' -and $membership[$dep].status -eq 'deleted')){throw 'Unresolved runtime dependency.'}
        }
    }
    foreach($run in $runs.Values){
        if(-not $run.Contains('artifact_ids')){continue}
        $seen=@{}
        foreach($id in $run.artifact_ids){
            if($seen[$id] -or -not $membership.ContainsKey($id) -or $membership[$id].run_id -cne $run.id){throw 'Missing or duplicated run member.'}
            $seen[$id]=$true
        }
    }
    foreach($entry in $records | Where-Object status -ne deleted){
        if($paths.ContainsKey($entry.path)){throw 'Duplicate ownership.'}
        $paths[$entry.path]=$true
    }
    foreach($path in $paths.Keys){
        $parent=$path
        while($parent.Contains('/')){
            $parent=$parent.Substring(0,$parent.LastIndexOf('/'))
            if($paths.ContainsKey($parent)){throw 'Overlapping registered artifacts.'}
        }
    }
    return $records
}
function Read-RunArtifacts([string]$Root,$Run) {
    # New runs own a short membership list. Older runs require the full ledger.
    # Global inventory and cleanup always read the authoritative artifact files.
    if($Run.id -cnotmatch '^run-[0-9a-f]{32}$' -or $Run.path -cne ".agents/runtime/runs/$($Run.id)"){throw 'Invalid run identity.'}
    if(-not $Run.Contains('artifact_ids')){
        return @(Read-RuntimeArtifacts $Root | Where-Object run_id -CEQ $Run.id)
    }
    $seen=@{}
    foreach($id in $Run.artifact_ids){
        if($id -cnotmatch '^artifact-[0-9a-f]{32}$' -or $seen[$id]){throw 'Invalid run membership.'}
        $seen[$id]=$true
        $entry=Read-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$id.json") "$PSScriptRoot/../schemas/runtime-artifact.schema.json"
        $absolute=Resolve-SafePath $Root $entry.path
        if($entry.id -cne $id -or $entry.run_id -cne $Run.id -or
           -not $entry.path.StartsWith($Run.path+'/',[StringComparison]::Ordinal) -or
           [IO.Path]::GetRelativePath($Root,$absolute).Replace('\','/') -cne $entry.path){throw 'Invalid run ownership.'}
        $entry
    }
}
function Add-RuntimeEvent([string]$Root,[string]$Id,[string]$Action,$Details) {
    Assert-RuntimeId $Id
    $path=Get-RuntimePath $Root "ledger/events/$([guid]::NewGuid().ToString('N')).json"
    Write-AgentJson $path @{schema_version='agents-runtime-event/v6';id=$Id;action=$Action;utc=[DateTimeOffset]::UtcNow.ToString('o');details=$Details} -NoClobber -Root $Root
}
function New-AgentRun {
    param([string]$Root,[string]$Purpose,[string]$Creator='Agents',[string]$TaskId='', [Nullable[DateTimeOffset]]$Now)
    if(-not $Purpose) { throw 'Run purpose is required.' }
    $id='run-'+[guid]::NewGuid().ToString('N');$path=".agents/runtime/runs/$id"
    $run=[ordered]@{schema_version='agents-run/v6';id=$id;path=$path;creator=$Creator;purpose=$Purpose;task_id=$TaskId;
        created_utc=(Get-RuntimeClock $Now).ToString('o');completed_utc=$null;status='active';artifact_ids=@()}
    [IO.Directory]::CreateDirectory((Resolve-SafePath $Root $path))|Out-Null
    Write-AgentJson (Get-RuntimePath $Root "ledger/runs/$id.json") $run -NoClobber -Root $Root
    return $run
}
function Register-AgentArtifact {
    param([string]$Root,[string]$RunId,[string]$Path,[ValidateSet('scratch','package','validation','task','backup')][string]$Category,
        [string]$Purpose,[string]$Creator='Agents',[string[]]$Dependencies=@(),[string[]]$RetainReasons=@(),[Nullable[DateTimeOffset]]$Now,$RuntimeLock)
    Assert-RuntimeId $RunId
    if($RuntimeLock){Assert-RuntimeLock $Root $RuntimeLock}else{$registrationLock=Enter-RuntimeLock $Root}
    try {
    $run=Read-AgentJson (Get-RuntimePath $Root "ledger/runs/$RunId.json")
    if($run.status -ne 'active' -or $run.Contains('pending_close')) { throw 'Only active runs without a pending close accept new artifacts.' }
    if($run.id -ne $RunId -or $run.path -ne ".agents/runtime/runs/$RunId" -or $Path -notlike "$($run.path)/*") { throw 'Artifacts must be within their canonical run.' }
    if([IO.Path]::GetRelativePath($Root,(Resolve-SafePath $Root $Path)).Replace('\','/') -cne $Path) { throw 'Noncanonical artifact path.' }
    if(-not $Purpose) { throw 'Artifact purpose is required.' }
    $records=@(Read-RunArtifacts $Root $run)
    if($run.creator -eq 'deploy' -and -not $RuntimeLock){throw 'Use the deployment command for deployment backups.'}
    if(($run.creator -eq 'task-state' -or @($records|Where-Object category -EQ 'task').Count) -and
       ($Category -ne 'task' -or $records.Count)){throw 'Task runs are reserved for a single task artifact.'}
    foreach($other in $records|Where-Object status -NE 'deleted') {
        if($Path -eq $other.path -or $Path.StartsWith($other.path+'/',[StringComparison]::OrdinalIgnoreCase) -or $other.path.StartsWith($Path+'/',[StringComparison]::OrdinalIgnoreCase)) { throw 'Artifact paths overlap.' }
    }
    if($Dependencies.Count){
        $available=@(Read-RuntimeArtifacts $Root|Where-Object status -NE 'deleted'|ForEach-Object id)
        foreach($dependency in $Dependencies) { if($dependency -cnotin $available) { throw "Unknown or deleted dependency: $dependency" } }
        if(@($Dependencies|Sort-Object -Unique).Count -ne $Dependencies.Count){throw 'Duplicate dependency.'}
    }
    if($Category -eq 'backup' -and -not $RetainReasons.Count){$RetainReasons=@('rollback dependency')}
    if($Category -eq 'task' -and -not $RuntimeLock){throw 'Use task save to register immutable revisions.'}
    $full=Resolve-SafePath $Root $Path
    if(Test-Path -LiteralPath $full) { throw 'Register a new payload before creating content.' }
    [IO.Directory]::CreateDirectory($full)|Out-Null
    $footprint=Get-RuntimeFootprint $Root $Path
    $entry=[ordered]@{schema_version='agents-artifact/v6';id='artifact-'+[guid]::NewGuid().ToString('N');run_id=$RunId;task_id=$run.task_id;
        creator=$Creator;purpose=$Purpose;category=$Category;path=$Path;created_utc=(Get-RuntimeClock $Now).ToString('o');
        completed_utc=$null;expires_utc=$null;status='active';sha256=$footprint.digest;items=$footprint.items;
        dependencies=@($Dependencies);retain_reasons=@($RetainReasons);deleted_utc=$null}
    Write-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$($entry.id).json") $entry -NoClobber -Root $Root
    if($run.Contains('artifact_ids')){
        $run.artifact_ids+=@($entry.id)
        Write-AgentJson (Get-RuntimePath $Root "ledger/runs/$RunId.json") $run -Root $Root
    }
    Add-RuntimeEvent $Root $entry.id 'registered' @{path=$Path;purpose=$Purpose}
    return $entry
    } finally {if(-not $RuntimeLock){Exit-RuntimeLock $registrationLock}}
}
function Get-ClosureDigest($Entry){
    # The footprint digest already covers every child. Bind the remaining
    # metadata without a second recursive serialization of large payloads.
    $meta=@{}
    foreach($key in $Entry.Keys){if($key -cne 'items'){$meta[$key]=$Entry[$key]}}
    return Get-TextHash (ConvertTo-AgentCanonicalJson $meta)
}
function Complete-AgentRun {
    param([string]$Root,[string]$RunId,[ValidateSet('completed','failed','interrupted')][string]$Status='completed',[Nullable[DateTimeOffset]]$Now,$RuntimeLock)
    Assert-RuntimeId $RunId
    if($RuntimeLock){Assert-RuntimeLock $Root $RuntimeLock}else{$lock=Enter-RuntimeLock $Root}
    try {
        $runPath=Get-RuntimePath $Root "ledger/runs/$RunId.json";$run=Read-AgentJson $runPath
        if($run.status -ne 'active') { throw 'Run is already closed; use explicit retirement to resolve a failure.' }
        $clock=Get-RuntimeClock $Now;$policy=Get-RuntimePolicy $Root
        if($run.id -cne $RunId){throw 'Run identity mismatch.'}
        if($run.creator -eq 'deploy' -and -not $RuntimeLock){throw 'Use the deployment command for deployment backups.'}
        $entries=@(Read-RunArtifacts $Root $run)
        $journal=$entries.Count -gt 0 -and $run.creator -ne 'deploy' -and -not @($entries|Where-Object category -eq 'task').Count
        $retry=$run.Contains('pending_close')
        if($retry){
            $intent=$run.pending_close
            if(-not $journal -or $Status -cne $intent.status -or $entries.Count -ne $intent.members.Count){throw 'Pending run closure requires the original status and members.'}
            $clock=[DateTimeOffset]::Parse($intent.completed_utc)
        }
        $members=@{}
        $prepared=@(foreach($entry in $entries) {
            if($entry.category -eq 'task' -and -not $RuntimeLock){throw 'Use task complete or task reconcile for task checkpoints.'}
            $footprint=Get-RuntimeFootprint $Root $entry.path
            if($retry){
                $member=$intent.members[$entry.id]
                if(-not $member -or $member.sha256 -cne $footprint.digest -or $member.path -cne $entry.path){throw 'Payload changed during interrupted run closure.'}
                if($entry.status -ne 'active'){
                    if($entry.status -cne $Status -or $entry.completed_utc -cne $intent.completed_utc -or
                       (Get-ClosureDigest $entry) -cne $member.record -or -not (Test-RuntimeArtifactFootprint $entry $footprint)){throw 'Closed member changed after interruption.'}
                    continue
                }
            }
            if($entry.status -ne 'active'){throw 'Interrupted run closure needs reconciliation.'}
            $entry.sha256=$footprint.digest;$entry.items=$footprint.items;$entry.status=$Status;$entry.completed_utc=$clock.ToString('o')
            if($Status -ne 'completed') { $entry.retain_reasons=@($entry.retain_reasons)+@("unresolved-$Status") }
            $entry.expires_utc=if($entry.retain_reasons.Count){$null}else{$clock.AddDays($policy.days[$entry.category]).ToString('o')}
            if($journal){
                $digest=Get-ClosureDigest $entry
                if($retry -and $member.record -cne $digest){throw 'Member metadata changed after interruption.'}
                $members[$entry.id]=@{path=$entry.path;sha256=$entry.sha256;record=$digest}
            }
            $entry
        })
        # Persist the reviewed result before the first of several ledger writes.
        # A retry must reproduce every original member and cannot change the outcome.
        if($journal -and -not $retry){
            $run['pending_close']=@{status=$Status;completed_utc=$clock.ToString('o');members=$members}
            Write-AgentJson $runPath $run -Root $Root
        }
        foreach($entry in $prepared) { Write-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$($entry.id).json") $entry -Root $Root }
        $run.Remove('pending_close')
        $run.status=$Status;$run.completed_utc=$clock.ToString('o');Write-AgentJson $runPath $run -Root $Root
        $artifactIds=@($entries|ForEach-Object id)
        Add-RuntimeEvent $Root $RunId $Status @{artifacts=$artifactIds}
        return $run
    } finally { if(-not $RuntimeLock){Exit-RuntimeLock $lock} }
}
function Retire-AgentArtifact {
    param([string]$Root,[string]$Id,[string]$Reason,[Nullable[DateTimeOffset]]$Now)
    Assert-RuntimeId $Id
    if([string]::IsNullOrWhiteSpace($Reason)) { throw 'Explicit retirement reason is required.' }
    $lock=Enter-RuntimeLock $Root
    try {
        $entry=Read-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$Id.json")
        if($entry.status -eq 'deleted' -or $entry.status -eq 'active') { throw 'Close the run before retirement.' }
        $ownerRun=Read-AgentJson (Get-RuntimePath $Root "ledger/runs/$($entry.run_id).json")
        if($ownerRun.status -eq 'active' -or $ownerRun.Contains('pending_close')){throw 'Close the run before retirement.'}
        if($entry.category -eq 'backup') {
            $journalPath=Resolve-SafePath $Root "$($entry.path)/journal.json"
            if(Test-Path -LiteralPath $journalPath){
                $journal=Read-AgentJson $journalPath
                if($journal.id -cnotmatch '^deploy-[a-f0-9]{32}$'){throw 'Invalid deployment journal.'}
                $pointer=Read-AgentJson (Get-RuntimePath $Root "ledger/deployments/$($journal.id).json")
                if($journal.status -notin 'committed','rolled_back' -or $pointer.Contains('rollback') -or $pointer.artifact_id -cne $entry.id){
                    throw 'Interrupted deployment must be rolled back or reconciled before retiring its backup.'
                }
            }
        }
        $footprint=Get-RuntimeFootprint $Root $entry.path
        if(-not(Test-RuntimeArtifactFootprint $entry $footprint)) { throw 'Artifact changed; reconcile before retirement.' }
        $previousDigest=$entry.sha256;$entry.sha256=$footprint.digest;$entry.items=$footprint.items
        $clock=Get-RuntimeClock $Now;$entry.status='completed';$entry.retain_reasons=@();$entry.completed_utc=$clock.ToString('o')
        $entry.expires_utc=$clock.AddDays((Get-RuntimePolicy $Root).days[$entry.category]).ToString('o')
        Write-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$Id.json") $entry -Root $Root
        Add-RuntimeEvent $Root $Id 'retired' @{reason=$Reason;previous_sha256=$previousDigest;sha256=$entry.sha256}
        return $entry
    } finally { Exit-RuntimeLock $lock }
}
function Get-RuntimeInventory([string]$Root,[switch]$Expand) {
    $runtime=Get-RuntimePath $Root '.';$prior=@{};$runs=@{}
    $records=@(Read-RuntimeArtifacts $Root $runs);$unknown=[Collections.Generic.List[string]]::new();$issues=[Collections.Generic.List[string]]::new()
    if(Test-Path -LiteralPath $runtime) {
        $items=@()
        $archive=Get-RuntimePath $Root 'state/archive.json'
        $prior=@{}
        if(Test-Path -LiteralPath $archive){
            $prior=Read-AgentJson $archive
            if($prior.schema_version -ne 'agents-archive/v6'){throw 'Unknown archive format.'}
        }
        $frozen=@{}
        if($prior.Count){foreach($id in $prior.runs){$frozen[$id]=$true}}
        try {
            foreach($section in 'ledger/v6','state/v6'){
                if(Test-Path -LiteralPath (Resolve-SafePath $Root ".agents/runtime/$section")){
                    $items+=(Get-RuntimeFootprint $Root ".agents/runtime/$section" -PathsOnly).items
                }
            }
            $items+=@(foreach($node in Get-ChildItem -LiteralPath $runtime -Force) {
                $null=Resolve-SafePath $Root ".agents/runtime/$($node.Name)"
                if($node.Name -notin @('runs','ledger','state') -and (-not $prior.Count -or $node.Name -notin $prior.extra)){$unknown.Add($node.Name)}
                if($node.Name -in @('ledger','state')){
                    foreach($part in Get-ChildItem -Force -LiteralPath $node.FullName) {
                        if($part.Name -eq 'v6'){continue}
                        $name="$($node.Name)/$($part.Name)"
                        $null=Resolve-SafePath $Root ".agents/runtime/$name"
                        if(-not $prior.Count -or $name -notin $prior.extra){$unknown.Add($name)}
                    }
                }
            })
            $items+=@(foreach($child in Get-ChildItem -Force -LiteralPath (Get-RuntimePath $Root 'runs') -ErrorAction SilentlyContinue) {
                $relative=".agents/runtime/runs/$($child.Name)"
                if($frozen.ContainsKey($child.Name)){$null=Resolve-SafePath $Root $relative;continue}
                if(-not $child.PSIsContainer -or $child.Name -cnotmatch '^run-[a-f0-9]{32}$' -or
                   (-not $runs.ContainsKey($child.Name) -and -not [IO.File]::Exists((Get-RuntimePath $Root "ledger/runs/$($child.Name).json")))){$unknown.Add($relative);continue}
                (Get-RuntimeFootprint $Root $relative -PathsOnly).items
            })
        } catch { $issues.Add($_.Exception.Message);$items=@() }
        $owners=@{}
        $registered=@{}
        foreach($run in $runs.Values){
            if($run.Contains('pending_close')){$issues.Add("Pending run closure: $($run.id) ($($run.pending_close.status))")}
        }
        foreach($record in $records) {
            $registered[$record.id]=$record.run_id
            $ownerRun=$runs[$record.run_id]
            if(($ownerRun.status -eq 'active') -ne ($record.status -eq 'active') -and -not $ownerRun.Contains('pending_close')){
                $issues.Add("Run and artifact disagree: $($record.id)")
            }
            if($record.status -eq 'deleted') { continue }
            if(-not [IO.Directory]::Exists([IO.Path]::Combine($Root,$record.path))){
                $issues.Add("Missing artifact: $($record.id)")
            }
            if($record.category -eq 'task'){
                try{
                    Assert-RuntimeId $record.task_id
                    $pointer=Read-AgentJson (Get-RuntimePath $Root "state/tasks/$($record.task_id).json")
                    $taskRun=$ownerRun
                    if($pointer.schema_version -cne 'agents-task-pointer/v6' -or $pointer.artifact_id -cne $record.id -or
                       $pointer.id -cne $record.task_id -or $pointer.status -cne $record.status -or $taskRun.status -cne $record.status -or
                       $pointer.base_path -cne $record.path -or $pointer.run_id -cne $record.run_id -or
                       $pointer.path -cne "$($record.path)/revision-$($pointer.revision).json" -or
                       (Get-AgentHash (Resolve-SafePath $Root $pointer.path)) -cne $pointer.sha256){throw 'Task mismatch.'}
                }catch{$issues.Add("Task requires reconciliation: $($record.id)")}
            }
            if(-not $owners.ContainsKey($record.run_id)) { $owners[$record.run_id]=[Collections.Generic.List[string]]::new() }
            $owners[$record.run_id].Add($record.path)
        }
        foreach($file in Get-ChildItem -LiteralPath (Get-RuntimePath $Root 'ledger/runs') -File -Filter '*.json' -ErrorAction SilentlyContinue){
            if($runs.ContainsKey($file.BaseName)){continue}
            $run=Read-AgentJson (Get-RuntimePath $Root "ledger/runs/$($file.Name)")
            if($run.Contains('artifact_ids')){
                foreach($id in $run.artifact_ids){
                    if($registered[$id] -cne $file.BaseName){$issues.Add("Missing run member: $id")}
                }
            }
        }
        foreach($item in $items) {
            $p=$item.path
            if($item.kind -eq 'file' -and $p -match '^\.agents/runtime/(ledger/v6/(artifacts/artifact-[a-f0-9]{32}\.json|runs/run-[a-f0-9]{32}\.json|events/[a-f0-9]{32}\.json|writes/[a-f0-9]{32}\.(start|end)\.json|deployments/deploy-[a-f0-9]{32}\.json)|state/v6/(tasks/[A-Za-z0-9_-]+\.json|hooks/[a-f0-9]{64}\.json|staging/[a-f0-9]{32}\.tmp|locks/[A-Za-z0-9_-]+\.lock|(memory-index|task-index|archive)\.json))$') { continue }
            $covered=$false
            if($p -match '^\.agents/runtime/runs/([^/]+)/') {
                $runId=$Matches[1]
                if($owners.ContainsKey($runId)) {
                    foreach($owned in $owners[$runId]) {
                        if($p -eq $owned -or $p.StartsWith($owned+'/',[StringComparison]::OrdinalIgnoreCase) -or ($item.kind -eq 'directory' -and $owned.StartsWith($p+'/',[StringComparison]::OrdinalIgnoreCase))) { $covered=$true;break }
                    }
                }
            }
            if(-not $covered -and ($item.kind -eq 'file' -or $p -match '^\.agents/runtime/runs/[^/]+/.+')) { $unknown.Add($p) }
        }
        $writes=Get-RuntimePath $Root 'ledger/writes'
        foreach($start in Get-ChildItem -LiteralPath $writes -File -Filter '*.start.json' -ErrorAction SilentlyContinue) {
            if(-not(Test-Path -LiteralPath (Join-Path $writes ($start.Name.Replace('.start.json','.end.json'))))) { $issues.Add("Unreconciled write: $($start.Name)") }
        }
    }
    $listed=@(if($Expand){$records}else{foreach($record in $records) {
        $summary=[ordered]@{};foreach($key in @('id','run_id','task_id','creator','purpose','category','path','created_utc','completed_utc','expires_utc','status','sha256','dependencies','retain_reasons','deleted_utc')) { $summary[$key]=$record[$key] }
        $summary['item_count']=$record.items.Count;$summary
    }})
    return @{archive=$(if($prior.Count){$prior.summary}else{$null});artifacts=@($listed);unknown=@($unknown.ToArray());issues=@($issues.ToArray());
        excluded_controls=@('Git metadata','Codex native state','unregistered external tool caches')}
}
function Get-RuntimeCleanupPlan {
    param([string]$Root,[Nullable[DateTimeOffset]]$Now,[switch]$IgnoreRuntimeLock,[string]$Id)
    $clock=Get-RuntimeClock $Now;$inventory=Get-RuntimeInventory $Root -Expand
    $blocked=[Collections.Generic.List[string]]::new();foreach($x in @($inventory.unknown)+@($inventory.issues)) { $blocked.Add($x) }
    $locks=Get-RuntimePath $Root 'state/locks'
    if(Test-Path -LiteralPath $locks) {
        foreach($file in Get-ChildItem -LiteralPath $locks -File) { if($file.Name -ne 'runtime.lock' -or -not $IgnoreRuntimeLock) { $blocked.Add("Active or interrupted lock: $($file.Name)") } }
    }
    foreach($file in Get-ChildItem -LiteralPath (Get-RuntimePath $Root 'state/staging') -Filter '*.tmp' -File -ErrorAction SilentlyContinue) { $blocked.Add("Unreconciled staging: $($file.Name)") }
    $excluded=[Collections.Generic.List[object]]::new()
    $entries=@($inventory.artifacts)
    if($Id -and $Id -notin @($entries|ForEach-Object id)){throw 'Unknown artifact ID.'}
    $candidates=[Collections.Generic.List[object]]::new()
    $dependencies=@{}
    foreach($item in $entries){
        if($item.status -ne 'deleted'){foreach($dependency in $item.dependencies){$dependencies[$dependency]=$true}}
    }
    foreach($entry in $entries){
        if(($Id -and $Id -ne $entry.id) -or $entry.status -eq 'deleted'){continue}
        $why=if($entry.status -ne 'completed' -or $entry.retain_reasons.Count -or -not $entry.expires_utc){"protected $($entry.status)"}
            elseif($clock -lt [DateTimeOffset]::Parse($entry.expires_utc)){'not expired'}
            elseif($dependencies[$entry.id]){'required dependency'}
        if($why){$excluded.Add(@{id=$entry.id;reason=$why});continue}
        try {
            $footprint=Get-RuntimeFootprint $Root $entry.path
            if(-not(Test-RuntimeArtifactFootprint $entry $footprint)) { throw "Changed or unknown artifact content: $($entry.id)" }
            $pointers=@()
            if($entry.category -eq 'task') {
                Assert-RuntimeId $entry.task_id
                $file=Get-RuntimePath $Root "state/tasks/$($entry.task_id).json"
                $pointer=Read-AgentJson $file
                if($pointer.status -cne 'completed' -or $pointer.artifact_id -cne $entry.id){throw 'Task ownership requires reconciliation.'}
                $pointers+=@(@{path=[IO.Path]::GetRelativePath($Root,$file).Replace('\','/');sha256=(Get-AgentHash $file)})
            }
            $candidates.Add(@{id=$entry.id;path=$entry.path;sha256=$entry.sha256;record_sha256=(Get-AgentHash (Get-RuntimePath $Root "ledger/artifacts/$($entry.id).json"));state_pointers=$pointers})
        } catch { $excluded.Add(@{id=$entry.id;reason=$_.Exception.Message}) }
    }
    $plan=[ordered]@{schema_version='agents-cleanup-plan/v6';root=[IO.Path]::GetFullPath($Root);as_of_utc=$clock.ToString('o');
        id=$Id;excluded=@($excluded.ToArray()|Sort-Object { $_.id });candidates=@($candidates.ToArray()|Sort-Object { $_.id });blocked=@($blocked.ToArray()|Sort-Object -Unique)}
    $plan['digest']=Get-TextHash (ConvertTo-AgentCanonicalJson $plan)
    return $plan
}
function Invoke-RuntimeCleanup {
    param([string]$Root,$Plan,[string]$ExpectedDigest,[Nullable[DateTimeOffset]]$Now)
    if(-not $ExpectedDigest -or $ExpectedDigest -ne $Plan.digest) { throw 'Cleanup requires the preview digest.' }
    if($Plan.root -cne [IO.Path]::GetFullPath($Root)) { throw 'Cleanup root differs from preview.' }
    $payload=[ordered]@{};foreach($k in @('schema_version','root','as_of_utc','id','excluded','candidates','blocked')) { $payload[$k]=$Plan[$k] }
    if((Get-TextHash (ConvertTo-AgentCanonicalJson $payload)) -ne $ExpectedDigest) { throw 'Cleanup plan was altered.' }
    $lock=Enter-RuntimeLock $Root
    try {
        $fresh=Get-RuntimeCleanupPlan $Root ([DateTimeOffset]::Parse($Plan.as_of_utc)) -IgnoreRuntimeLock -Id $Plan.id
        if($fresh.digest -ne $ExpectedDigest -or $fresh.blocked.Count) { throw "Cleanup preview no longer safe: $($fresh.blocked -join '; ')" }
        $clock=Get-RuntimeClock $Now
        if($clock -lt [DateTimeOffset]::Parse($Plan.as_of_utc)) { throw 'Cleanup clock precedes preview.' }
        # Check every candidate before deleting any payload.
        foreach($candidate in $fresh.candidates) {
            $entry=Read-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$($candidate.id).json")
            if($clock -lt [DateTimeOffset]::Parse($entry.expires_utc) -or -not(Test-RuntimeArtifactFootprint $entry (Get-RuntimeFootprint $Root $entry.path))) { throw 'Cleanup inputs changed.' }
            foreach($pointer in $candidate.state_pointers) { if((Get-AgentHash (Resolve-SafePath $Root $pointer.path)) -ne $pointer.sha256) { throw 'Task pointer changed.' } }
        }
        foreach($candidate in $fresh.candidates) {
            $recordPath=Get-RuntimePath $Root "ledger/artifacts/$($candidate.id).json";$entry=Read-AgentJson $recordPath
            if((Get-AgentHash $recordPath) -ne $candidate.record_sha256){throw 'Ownership changed.'}
            if(@(Get-ChildItem -File -LiteralPath (Get-RuntimePath $Root 'state/locks')|Where-Object Name -ne 'runtime.lock').Count){throw 'Concurrent lock.'}
            # The fresh plan rechecks every dependency under the exclusive
            # runtime lock. Task saves and registrations hold the same lock.
            foreach($pointer in $candidate.state_pointers){
                if((Get-AgentHash (Resolve-SafePath $Root $pointer.path)) -cne $pointer.sha256){throw 'Task pointer changed.'}
            }
            $full=Resolve-SafePath $Root $entry.path
            if(-not(Test-RuntimeArtifactFootprint $entry (Get-RuntimeFootprint $Root $entry.path))) { throw 'Concurrent artifact change; remaining payloads preserved.' }
            Add-RuntimeEvent $Root $entry.id 'delete-started' @{path=$entry.path;sha256=$entry.sha256;plan_digest=$ExpectedDigest}
            # The footprint proves every child, including directories, is owned and not a link.
            Remove-OwnedPayload $Root $entry.path $entry.items
            foreach($pointer in $candidate.state_pointers) {
                $pointerFull=Resolve-SafePath $Root $pointer.path
                if($pointer.path -notmatch '^\.agents/runtime/state/v6/tasks/[A-Za-z0-9_-]+\.json$' -or (Get-AgentHash $pointerFull) -ne $pointer.sha256) { throw 'Task pointer changed after payload removal; reconcile before resuming.' }
                Remove-Item -LiteralPath $pointerFull
            }
            $entry.status='deleted';$entry.deleted_utc=$clock.ToString('o');$entry.items=@()
            Write-AgentJson $recordPath $entry -Root $Root
            Add-RuntimeEvent $Root $entry.id 'deleted' @{path=$entry.path;sha256=$entry.sha256;plan_digest=$ExpectedDigest}
            $runPath=Get-RuntimePath $Root "runs/$($entry.run_id)"
            if((Test-Path -LiteralPath $runPath) -and @(Get-ChildItem -Force -LiteralPath $runPath).Count -eq 0) {
                [IO.Directory]::Delete($runPath,$false)
                Add-RuntimeEvent $Root $entry.run_id 'empty-run-removed' @{path=".agents/runtime/runs/$($entry.run_id)"}
            }
        }
        return @{deleted=@($fresh.candidates|ForEach-Object id);plan_digest=$ExpectedDigest}
    } finally { Exit-RuntimeLock $lock }
}
function Invoke-AgentChild {
    param([string]$Root,[string]$RunId,[scriptblock]$Action)
    $relative=".agents/runtime/runs/$RunId/child-temp-$([guid]::NewGuid().ToString('N'))"
    $temp=Resolve-SafePath $Root $relative
    $artifact=Register-AgentArtifact $Root $RunId $relative 'scratch' 'Supported subprocess temporary files'
    $old=@{TEMP=$env:TEMP;TMP=$env:TMP;TMPDIR=$env:TMPDIR;AGENTS_RUN_ID=$env:AGENTS_RUN_ID}
    try {
        $env:TEMP=$temp;$env:TMP=$temp;$env:TMPDIR=$temp;$env:AGENTS_RUN_ID=$RunId
        Push-Location -LiteralPath $Root
        try { & $Action } finally { Pop-Location }
    }
    finally { foreach($key in $old.Keys) { [Environment]::SetEnvironmentVariable($key,$old[$key],'Process') } }
}
function Remove-OwnedPayload([string]$Root,[string]$Path,$Items){
    $boundary=Resolve-SafePath $Root $Path
    if($Path -notmatch '^\.agents/runtime/runs/run-[a-f0-9]{32}/'){throw 'Invalid removal boundary.'}
    foreach($item in $Items | Sort-Object { $_.path.Length } -Descending){
        if($item.path -cne $Path -and -not $item.path.StartsWith($Path+'/',[StringComparison]::Ordinal)){throw 'Invalid child.'}
        $full=Resolve-SafePath $Root $item.path
        if($item.kind -eq 'directory'){[IO.Directory]::Delete($full,$false)}
        elseif((Get-AgentHash $full) -eq $item.sha256){Remove-Item -LiteralPath $full -Force}
        else{throw 'Changed child preserved.'}
    }
}
