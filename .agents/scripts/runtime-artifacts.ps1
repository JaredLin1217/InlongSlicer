#requires -Version 7.4
param([ValidateSet('Create','Register','Complete','List','PlanCleanup','Cleanup','Retire','Reconcile')][string]$Action='List',
    [string]$Root,[string]$RunId,[string]$Id,[string]$Path,[string]$Purpose,[string]$TaskId='',
    [ValidateSet('scratch','package','validation','task','backup')][string]$Category='scratch',
    [ValidateSet('completed','failed','interrupted')][string]$Status='completed',
    [string[]]$Dependencies=@(),[string[]]$RetainReasons=@(),[string]$InputPath,[string]$ExpectedDigest,[string]$Reason,
    [switch]$ReadOnly,[switch]$Expand,[Nullable[DateTimeOffset]]$Now)
. "$PSScriptRoot/agent-runtime.ps1"
if(-not $Root) { $Root=Get-AgentRoot }
if(($ReadOnly -or $env:AGENTS_READ_ONLY -eq '1') -and ($Action -notin @('List','PlanCleanup','Reconcile') -or ($Action -eq 'Reconcile' -and ($Id -or $InputPath)))) { throw 'Read-only runtime commands only inspect or preview.' }
$result=switch($Action) {
    Create { New-AgentRun -Root $Root -Purpose $Purpose -TaskId $TaskId -Now $Now }
    Register { Register-AgentArtifact -Root $Root -RunId $RunId -Path $Path -Category $Category -Purpose $Purpose -Dependencies $Dependencies -RetainReasons $RetainReasons -Now $Now }
    Complete { Complete-AgentRun -Root $Root -RunId $RunId -Status $Status -Now $Now }
    List { Get-RuntimeInventory $Root -Expand:$Expand }
    PlanCleanup { Get-RuntimeCleanupPlan -Root $Root -Now $Now -Id $Id }
    Cleanup { Invoke-RuntimeCleanup -Root $Root -Plan (Read-AgentJson (Resolve-SafePath $Root $InputPath)) -ExpectedDigest $ExpectedDigest -Now $Now }
    Retire { Retire-AgentArtifact -Root $Root -Id $Id -Reason $Reason -Now $Now }
    Reconcile {
        if(-not $Id -and -not $InputPath) { Get-RuntimeInventory $Root; break }
        if(-not $ExpectedDigest -or -not $Reason) { throw 'Reconciliation requires an observed digest and explicit reason.' }
        if($InputPath){throw 'Reconciliation requires an ID.'}
        if($Id -match '^artifact-[a-f0-9]{32}$') {
            $recordPath=Get-RuntimePath $Root "ledger/artifacts/$Id.json"
            if((Get-AgentHash $recordPath) -ne $ExpectedDigest) { throw 'Artifact record changed.' }
            $entry=Read-AgentJson $recordPath
            $events=@(Get-ChildItem -LiteralPath (Get-RuntimePath $Root 'ledger/events') -File -Filter '*.json'|ForEach-Object { Read-AgentJson $_.FullName }|Where-Object { $_.id -eq $Id -and $_.action -eq 'delete-started' -and $_.details.sha256 -eq $entry.sha256 })
            if(-not $events.Count -or $entry.status -ne 'completed' -or $entry.retain_reasons.Count -or -not $entry.expires_utc -or (Get-RuntimeClock $Now) -lt [DateTimeOffset]::Parse($entry.expires_utc)) { throw 'Only eligible interrupted deletions can be reconciled.' }
            $lock=Enter-RuntimeLock $Root
            try {
                $records=@(Read-RuntimeArtifacts $Root)
                if(@($records|Where-Object { $_.status -ne 'deleted' -and $Id -in $_.dependencies }).Count) { throw 'Artifact acquired a protected dependency.' }
                $inventory=Get-RuntimeInventory $Root
                # A stop between payload removal and the ledger update is
                # recoverable only for the reviewed delete-started record.
                $allowed=@("Missing artifact: $Id")
                if($entry.category -eq 'task' -and -not (Test-Path -LiteralPath (Resolve-SafePath $Root $entry.path))){
                    $allowed+=@("Task requires reconciliation: $Id")
                }
                if($inventory.unknown.Count -or @($inventory.issues|Where-Object {$_ -cnotin $allowed}).Count) { throw 'Runtime inventory needs review before deletion recovery.' }
                if(@(Get-ChildItem -LiteralPath (Get-RuntimePath $Root 'state/locks') -File|Where-Object Name -NE 'runtime.lock').Count) { throw 'Other runtime locks prevent reconciliation.' }
                if((Get-AgentHash $recordPath) -ne $ExpectedDigest) { throw 'Artifact changed after lock acquisition.' }
                $tasks=Get-RuntimePath $Root 'state/tasks';$pointers=@()
                foreach($file in Get-ChildItem -LiteralPath $tasks -File -Filter '*.json' -ErrorAction SilentlyContinue) {
                    $pointer=Read-AgentJson (Get-RuntimePath $Root "state/tasks/$($file.Name)")
                    if($pointer.artifact_id -ne $Id) { continue }
                    if($entry.category -ne 'task' -or $file.BaseName -cne $entry.task_id -or $pointer.id -cne $entry.task_id -or
                        $pointer.base_path -cne $entry.path -or $pointer.run_id -cne $entry.run_id -or $pointer.status -ne 'completed') { throw 'Active or mismatched task pointer prevents reconciliation.' }
                    $null=Resolve-SafePath $Root ([IO.Path]::GetRelativePath($Root,$file.FullName).Replace('\','/'))
                    $pointers+=@(@{path=$file.FullName;sha256=(Get-AgentHash $file.FullName)})
                }
                $full=Resolve-SafePath $Root $entry.path
                if(Test-Path -LiteralPath $full) {
                    $remaining=Get-RuntimeFootprint $Root $entry.path
                    foreach($item in $remaining.items) {
                        $original=@($entry.items|Where-Object path -EQ $item.path)
                        if($original.Count -ne 1 -or $original[0].sha256 -ne $item.sha256 -or $original[0].kind -ne $item.kind) { throw 'Interrupted deletion contains unknown or changed content.' }
                    }
                    Remove-OwnedPayload $Root $entry.path $remaining.items
                }
                foreach($pointer in $pointers) {
                    if((Get-AgentHash $pointer.path) -ne $pointer.sha256) { throw 'Task pointer changed during recovery.' }
                    Remove-Item -LiteralPath $pointer.path
                }
                $entry.status='deleted';$entry.deleted_utc=(Get-RuntimeClock $Now).ToString('o');$entry.items=@()
                Write-AgentJson $recordPath $entry -Root $Root
                Add-RuntimeEvent $Root $Id 'deletion-reconciled' @{reason=$Reason;sha256=$entry.sha256}
                @{reconciled=$Id;status='deleted'}
            } finally { Exit-RuntimeLock $lock }
        } elseif($Id -like 'lock-*') {
            $name=$Id.Substring(5);Assert-RuntimeId $name;$lockPath=Get-RuntimePath $Root "state/locks/$name.lock"
            if((Get-AgentHash $lockPath) -ne $ExpectedDigest) { throw 'Lock changed.' }
            $owner=Read-AgentJson $lockPath;$process=Get-Process -Id $owner.pid -ErrorAction SilentlyContinue
            if($process -and $process.StartTime.ToUniversalTime().ToString('o') -eq $owner.process_start_utc) { throw 'Lock owner is still running.' }
            $handle=[IO.File]::Open($lockPath,[IO.FileMode]::Open,[IO.FileAccess]::ReadWrite,[IO.FileShare]::None);$handle.Dispose()
            Remove-Item -LiteralPath $lockPath
            Add-RuntimeEvent $Root $Id 'lock-reconciled' @{sha256=$ExpectedDigest;reason=$Reason}
            @{reconciled=$Id}
        } else {
            if($Id -notmatch '^[a-f0-9]{32}$') { throw 'Specify a staging write ID or lock name.' }
            $startPath=Get-RuntimePath $Root "ledger/writes/$Id.start.json"
            if((Get-AgentHash $startPath) -ne $ExpectedDigest) { throw 'Staging journal changed.' }
            $start=Read-AgentJson $startPath;$end=Get-RuntimePath $Root "ledger/writes/$Id.end.json"
            if(Test-Path -LiteralPath $end) { throw 'Write is already reconciled.' }
            if($start.staging -ne ".agents/runtime/state/v6/staging/$Id.tmp") { throw 'Invalid staging journal path.' }
            $stage=Resolve-SafePath $Root $start.staging
            if(Test-Path -LiteralPath $stage) {
                if((Get-AgentHash $stage) -ne $start.sha256) { throw 'Staging hash changed; preserved for review.' }
                Remove-Item -LiteralPath $stage
            }
            $committed=(Get-AgentHash (Resolve-SafePath $Root $start.destination)) -eq $start.sha256
            Write-AgentJournalFrame $end @{schema_version='agents-write/v6';id=$Id;phase='reconciled';committed=$committed;reason=$Reason;utc=[DateTimeOffset]::UtcNow.ToString('o')}
            @{reconciled=$Id;destination_matches=$committed;guidance='Inspect destination before resuming; no external action replay.'}
        }
    }
}
$result|ConvertTo-Json -Depth 80
