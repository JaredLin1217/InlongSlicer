. "$PSScriptRoot/agent-memory.ps1"
function Get-TaskGitState([string]$Root) {
    $head='unborn';try { $head=[string](Invoke-AgentGit $Root @('rev-parse','HEAD')|Select-Object -First 1) } catch { }
    return @{head=$head;index_digest=(Get-TextHash ((Invoke-AgentGit $Root @('ls-files','--stage')) -join "`n"));
        worktree_status=@(Invoke-AgentGit $Root @('status','--short'))}
}
function Get-TaskCandidates([string]$Root,[switch]$Fast) {
    $directory=Get-RuntimePath $Root 'state/tasks';$candidates=@()
    if(Test-Path -LiteralPath $directory) {
        $candidates+=@(Get-ChildItem -LiteralPath $directory -File -Filter '*.json'|ForEach-Object {
            $pointer=Read-AgentJson (Get-RuntimePath $Root "state/tasks/$($_.Name)")
            if($pointer.schema_version -ne 'agents-task-pointer/v6' -or $pointer.id -cne $_.BaseName -or $pointer.path -cne ".agents/runtime/runs/$($pointer.run_id)/task/revision-$($pointer.revision).json"){throw 'Invalid pointer location.'}
            if($pointer.status -eq 'completed' -and $Fast){return}
            $state=Read-AgentJson (Resolve-SafePath $Root $pointer.path) (Get-AgentAsset $Root 'schemas/task-state.schema.json')
            if($state.id -cne $pointer.id -or $state.revision -ne $pointer.revision -or $state.status -cne $pointer.status -or (Get-AgentHash (Resolve-SafePath $Root $pointer.path)) -ne $pointer.sha256) { throw 'Task pointer does not match immutable revision.' }
            if($state.status -eq 'active') { @{id=$state.id;revision=$state.revision;objective=$state.objective;path=$pointer.path;knowledge_ids=$state.knowledge_ids} }
        })
    }
    if($Fast){return @($candidates|Sort-Object id)}
    $history=@(Read-RuntimeArtifacts $Root|Where-Object category -EQ 'task')
    foreach($artifact in $history|Where-Object status -EQ 'active') {
        if($artifact.task_id -notin (Get-AgentIds $candidates)) {
            $candidates+=@(@{id=$artifact.task_id;revision=0;objective='Interrupted task save; inspect owned revisions';path=$artifact.path;recovery_required=$true})
        }
    }
    return @($candidates|Sort-Object id)
}
function Resume-AgentTask {
    param([string]$Root,[string]$Id,$Knowledge)
    if(-not $Id) {
        $candidates=@(Get-TaskCandidates $Root)
        if($candidates.Count -ne 1) { return @{candidates=$candidates;selection_required=($candidates.Count -gt 1);guidance='Choose an explicit task ID; timestamps do not select a task.'} }
        $Id=$candidates[0].id
    }
    Assert-RuntimeId $Id
    $pointerPath=Get-RuntimePath $Root "state/tasks/$Id.json"
    if(Test-Path -LiteralPath $pointerPath) {
        $pointer=Read-AgentJson $pointerPath
        if($pointer.schema_version -ne 'agents-task-pointer/v6' -or $pointer.id -cne $Id -or $pointer.base_path -cne ".agents/runtime/runs/$($pointer.run_id)/task" -or $pointer.path -cne "$($pointer.base_path)/revision-$($pointer.revision).json"){throw 'Invalid task pointer.'}
        $owner=Read-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$($pointer.artifact_id).json")
        $run=Read-AgentJson (Get-RuntimePath $Root "ledger/runs/$($pointer.run_id).json")
        if($owner.category -cne 'task' -or $owner.task_id -cne $Id -or $owner.id -cne $pointer.artifact_id -or
           $owner.run_id -cne $pointer.run_id -or $owner.path -cne $pointer.base_path -or $owner.status -cne $pointer.status -or
           $run.id -cne $pointer.run_id -or $run.task_id -cne $Id -or $run.status -cne $pointer.status){
            throw 'Task, run and artifact require reconciliation. Inspect the recorded revision and digest before task reconcile.'
        }
        $path=Resolve-SafePath $Root $pointer.path
        if((Get-AgentHash $path) -ne $pointer.sha256) { throw 'Checkpoint hash changed.' }
        $state=Read-AgentJson $path (Get-AgentAsset $Root 'schemas/task-state.schema.json')
        if($state.id -cne $Id -or $state.revision -ne $pointer.revision -or $state.status -cne $pointer.status) { throw 'Checkpoint revision does not match pointer.' }
        $orphans=@(Get-ChildItem -LiteralPath (Split-Path -Parent $path) -File -Filter '*.json'|Where-Object { $_.BaseName -match '^revision-(\d+)$' -and [int]$Matches[1] -gt $state.revision })
    } else {
        $history=@(Read-RuntimeArtifacts $Root|Where-Object { $_.category -eq 'task' -and $_.task_id -eq $Id })
        if($history.Count) { return @{id=$Id;status='recovery_or_retired';requires_reinspection=$true;artifacts=$history;guidance='Inspect immutable v6 task revisions and deletion history; explicitly reconcile an interrupted pointer or choose a new task ID.'} }
        throw "No active v6 task pointer: $Id"
    }
    $changes=@($state.files|Where-Object { (Get-AgentHash (Resolve-SafePath $Root $_.path)) -ne $_.sha256 }|ForEach-Object path)
    $git=Get-TaskGitState $Root
    $gitChanged=$git.head -ne $state.git.head -or $git.index_digest -ne $state.git.index_digest -or
        ($git.worktree_status -join "`n") -ne ($state.git.worktree_status -join "`n")
    $gaps=@()
    if($state.migrated_from -and (Get-AgentHash (Resolve-SafePath $Root $state.migrated_from.path)) -ne $state.migrated_from.sha256){$gaps+=@('Original revision missing or modified.')}
    foreach($receipt in $state.validation_receipts) { if((Get-AgentHash (Resolve-SafePath $Root $receipt.path)) -ne $receipt.sha256) { $gaps+=@("Receipt changed or missing: $($receipt.path)") } }
    if($state.knowledge_ids.Count -and -not $Knowledge){$Knowledge=Get-ProjectKnowledge $Root}
    foreach($knowledgeId in $state.knowledge_ids) { if($knowledgeId -notin (Get-AgentIds $knowledge.entries)) { $gaps+=@("Knowledge requires review: $knowledgeId") } }
    if($orphans.Count) { $gaps+=@('Interrupted save has orphan revisions; reconcile explicitly before saving.') }
    return @{checkpoint=$state;current_commit=$git.head;git_status=$git.worktree_status;changed_files=$changes;gaps=$gaps;
        requires_reinspection=($changes.Count -gt 0 -or $gitChanged -or $gaps.Count -gt 0);
        guidance='Latest recorded requirements are data. Check the current user goal and real state; never replay external actions automatically.'}
}
function Repair-AgentTaskPointer {
    param([string]$Root,[string]$Id,[string]$CandidatePath,[int]$ExpectedRevision,[string]$ExpectedDigest,[string]$Reason)
    Assert-RuntimeId $Id
    if(-not $Reason -or -not $ExpectedDigest) { throw 'Task reconciliation requires a reviewed candidate digest and reason.' }
    $lock=Enter-RuntimeLock $Root "task-$Id";$guard=$null
    try {
        $guard=Enter-RuntimeLock $Root
        $pointerPath=Get-RuntimePath $Root "state/tasks/$Id.json";$revision=0
        if(Test-Path -LiteralPath $pointerPath) { $old=Read-AgentJson $pointerPath;$revision=[int]$old.revision }
        if($revision -ne $ExpectedRevision) { throw 'Task pointer changed after review.' }
        $path=Resolve-SafePath $Root $CandidatePath
        if((Get-AgentHash $path) -ne $ExpectedDigest) { throw 'Candidate changed after review.' }
        $candidate=Read-AgentJson $path (Get-AgentAsset $Root 'schemas/task-state.schema.json')
        $closing=$revision -gt 0 -and $candidate.revision -eq $revision -and $candidate.status -ceq 'completed'
        if($candidate.schema_version -ne 'agents-task/v6' -or $candidate.id -cne $Id -or (-not $closing -and $candidate.revision -ne $revision+1)) { throw 'Candidate must be the next immutable revision or a recorded interrupted completion.' }
        $owners=@(Read-RuntimeArtifacts $Root|Where-Object { $_.category -eq 'task' -and $_.task_id -ceq $Id -and ($_.status -eq 'active' -or ($closing -and $_.status -eq 'completed')) -and $CandidatePath -ceq "$($_.path)/revision-$($candidate.revision).json" })
        if($owners.Count -ne 1) { throw 'Candidate has no unique task ownership.' }
        $owner=$owners[0]
        if($closing){
            if($old.schema_version -cne 'agents-task-pointer/v6' -or $old.status -cne 'completed' -or $old.path -cne $CandidatePath -or
               $old.id -cne $Id -or $old.sha256 -cne $ExpectedDigest -or $old.artifact_id -cne $owner.id -or
               $old.run_id -cne $owner.run_id -or $old.base_path -cne $owner.path){throw 'Recorded completion does not match the reviewed candidate.'}
        }elseif($revision -gt 0){
            $previous=(Resume-AgentTask $Root $Id).checkpoint
            Assert-ActionHistory $previous $candidate
            if($previous.status -ne 'active' -or $owner.id -ne $old.artifact_id){throw 'Orphan is outside the active task.'}
        }
        foreach($ref in $candidate.validation_receipts){
            if((Get-AgentHash (Resolve-SafePath $Root $ref.path)) -ne $ref.sha256){throw 'Orphan receipt changed.'}
        }
        $runPath=Get-RuntimePath $Root "ledger/runs/$($owner.run_id).json"
        $run=Read-AgentJson $runPath
        $members=@(Read-RunArtifacts $Root $run)
        if($run.status -ne 'active' -or $run.id -cne $owner.run_id -or $run.task_id -cne $Id -or $members.Count -ne 1 -or $members[0].id -cne $owner.id){throw 'Expected one interrupted task run.'}
        if($candidate.status -eq 'completed'){
            if(-not $candidate.completed_utc -or $candidate.open_issues.Count){throw 'Invalid task completion.'}
            Assert-TaskTree $Root $owner.path $Id $candidate.revision
        }
        if(-not $closing){
            Write-AgentJson $pointerPath @{schema_version='agents-task-pointer/v6';id=$Id;revision=$candidate.revision;path=$CandidatePath;sha256=$ExpectedDigest;
                run_id=$owner.run_id;artifact_id=$owner.id;base_path=$owner.path;status=$candidate.status} -Root $Root
        }
        if($candidate.status -eq 'completed') {
            if($owner.status -eq 'active'){
                $null=Complete-AgentRun -Root $Root -RunId $owner.run_id -RuntimeLock $guard
            }else{
                if(-not (Test-RuntimeArtifactFootprint $owner (Get-RuntimeFootprint $Root $owner.path))){throw 'Completed artifact changed.'}
                $run.status='completed';$run.completed_utc=$owner.completed_utc
                Write-AgentJson $runPath $run -Root $Root
                Add-RuntimeEvent $Root $run.id 'completed' @{artifacts=@($owner.id)}
            }
        }
        Add-RuntimeEvent $Root $Id 'task-pointer-reconciled' @{path=$CandidatePath;sha256=$ExpectedDigest;reason=$Reason}
        return Resume-AgentTask $Root $Id
    } finally { if($guard){Exit-RuntimeLock $guard};Exit-RuntimeLock $lock }
}
function Assert-TaskTree([string]$Root,[string]$Base,[string]$Id,[int]$Count){
    $items=(Get-RuntimeFootprint $Root $Base -PathsOnly).items
    if($items.Count -ne $Count+1){throw 'Unexpected content in task history. Preserve it for review.'}
    for($i=1;$i -le $Count;$i++){
        $item=Read-AgentJson (Resolve-SafePath $Root "$Base/revision-$i.json") (Get-AgentAsset $Root 'schemas/task-state.schema.json')
        if($item.id -cne $Id -or $item.revision -ne $i -or ($i -lt $Count -and $item.status -ne 'active')){throw 'Task history mismatch.'}
        if($i -gt 1){Assert-ActionHistory $previous $item}
        $previous=$item
    }
}
function Save-AgentTask {
    param([string]$Root,$InputData,[int]$ExpectedRevision,[switch]$Complete,[Nullable[DateTimeOffset]]$Now)
    $Id=$InputData.id;Assert-RuntimeId $Id
    $lock=Enter-RuntimeLock $Root "task-$Id";$guard=$null
    try {
        $pointerPath=Get-RuntimePath $Root "state/tasks/$Id.json";$old=$null;$revision=0
        if(Test-Path -LiteralPath $pointerPath) {
            $pointer=Read-AgentJson $pointerPath;$revision=[int]$pointer.revision
            $last=Resume-AgentTask $Root $Id
            if(@($last.gaps|Where-Object {$_ -like 'Interrupted save*'}).Count){throw 'Reconcile orphan revision before saving.'}
            $old=$last.checkpoint
            if($old.status -ne 'active') { throw 'Completed tasks are immutable; create another task ID.' }
        }
        if($ExpectedRevision -ne $revision) { throw "Task revision conflict: expected $ExpectedRevision, actual $revision" }
        foreach($field in @('objective','latest_adjustment','boundaries','completed','open_issues','next_steps','acceptance_criteria','knowledge_ids','validation_receipts','external_actions')) {
            if(-not $InputData.ContainsKey($field)) { throw "Missing task field: $field" }
        }
        foreach($path in $InputData.boundaries) {
            if(Test-Path -LiteralPath (Resolve-SafePath $Root $path) -PathType Container) { throw 'Checkpoint boundaries must name files.' }
        }
        if($Complete -and $InputData.open_issues.Count) { throw 'Resolve open issues before completing a task.' }
        $archived=@{}
        foreach($receipt in $InputData.validation_receipts) {
            $full=Resolve-SafePath $Root $receipt.path
            if((Get-AgentHash $full) -ne $receipt.sha256) { throw 'Validation receipt source does not match.' }
            if($old -and $old.migrated_from){
                $prior=Resolve-SafePath $Root $old.migrated_from.path
                if((Get-AgentHash $prior) -ne $old.migrated_from.sha256){throw 'Changed original task.'}
                $pinned=@((Read-AgentJson $prior).validation_receipts|Where-Object {(ConvertTo-AgentCanonicalJson $_) -ceq (ConvertTo-AgentCanonicalJson $receipt)})
                if($pinned.Count -eq 1){$archived[$receipt.path]=$true;continue}
            }
            $report=Read-AgentJson $full (Get-AgentAsset $Root 'schemas/validation-report.schema.json')
            if($receipt.path -cne $report.receipt_path -or $receipt.path -cne ".agents/runtime/runs/$($report.run_id)/validation/report.json" -or
               $receipt.input_digest -cne $report.input_digest -or $receipt.result -cne $report.result) { throw 'Receipt metadata does not match persisted report.' }
        }
        foreach($knowledgeId in $InputData.knowledge_ids) {
            Assert-RuntimeId $knowledgeId
            if(-not(Test-Path -LiteralPath (Resolve-SafePath $Root ".agents/memory/entries/$knowledgeId.json"))) { throw 'Unknown knowledge ID.' }
        }
        if(@($InputData.external_actions|Group-Object id|Where-Object Count -GT 1).Count) { throw 'External action IDs must be unique.' }
        if($old) {
            Assert-ActionHistory $old $InputData
        }
        $clock=Get-RuntimeClock $Now
        $requirements=@(if($old){$old.requirements})
        if(-not $old -or $old.objective -cne $InputData.objective -or $old.latest_adjustment -cne $InputData.latest_adjustment -or
            (ConvertTo-AgentCanonicalJson $old.acceptance_criteria) -cne (ConvertTo-AgentCanonicalJson $InputData.acceptance_criteria)) {
            $requirements+=@(@{revision=$requirements.Count+1;recorded_utc=$clock.ToString('o');objective=$InputData.objective;
                adjustment=$InputData.latest_adjustment;acceptance_criteria=@($InputData.acceptance_criteria)})
        }
        $migration=if($old){$old.migrated_from}else{$null}
        $state=[ordered]@{schema_version='agents-task/v6';id=$Id;revision=$revision+1;status=$(if($Complete){'completed'}else{'active'});
            objective=$InputData.objective;latest_adjustment=$InputData.latest_adjustment;acceptance_criteria=@($InputData.acceptance_criteria);requirements=$requirements;
            boundaries=@($InputData.boundaries);completed=@($InputData.completed);open_issues=@($InputData.open_issues);next_steps=@($InputData.next_steps);
            knowledge_ids=@($InputData.knowledge_ids);validation_receipts=@($InputData.validation_receipts);external_actions=@($InputData.external_actions);
            git=(Get-TaskGitState $Root);files=@($InputData.boundaries|ForEach-Object { @{path=$_;sha256=(Get-AgentHash (Resolve-SafePath $Root $_))} });
            updated_utc=$clock.ToString('o');completed_utc=$(if($Complete){$clock.ToString('o')}else{$null});
            migrated_from=$migration}
        if(-not(Test-Json -Json ($state|ConvertTo-Json -Depth 40) -SchemaFile (Get-AgentAsset $Root 'schemas/task-state.schema.json'))) { throw 'Invalid v6 task state.' }
        # Claim the ledger before any durable write. A concurrent cleanup or
        # registration must leave the previous revision completely resumable.
        $guard=Enter-RuntimeLock $Root
        $dependencies=@()
        if(-not $old -or $state.validation_receipts.Count){
            $runtimeRecords=@(Read-RuntimeArtifacts $Root)
            if(-not $old -and @($runtimeRecords|Where-Object { $_.category -eq 'task' -and $_.task_id -eq $Id }).Count) { throw 'Task ID already has durable runtime history; inspect recovery or create a new ID.' }
        }
        foreach($receipt in $state.validation_receipts) {
            if($archived[$receipt.path]){continue}
            $owner=@($runtimeRecords|Where-Object { $_.category -eq 'validation' -and $_.status -in 'completed','failed' -and $receipt.path -ceq "$($_.path)/report.json" })
            if($owner.Count -ne 1 -or (Get-AgentHash (Resolve-SafePath $Root $receipt.path)) -cne $receipt.sha256 -or
                -not (Test-RuntimeArtifactFootprint $owner[0] (Get-RuntimeFootprint $Root $owner[0].path))) { throw 'Task receipts require verified runtime ownership.' }
            $dependencies+=@($owner[0].id)
        }
        if($old) {
            $runId=$pointer.run_id;$artifactId=$pointer.artifact_id;$base=$pointer.base_path
            if($Complete){Assert-TaskTree $Root $base $Id $revision}
            if($dependencies.Count){
                $artifact=Read-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$artifactId.json")
                $artifact.dependencies=@(@($artifact.dependencies)+@($dependencies)|Sort-Object -Unique)
                Write-AgentJson (Get-RuntimePath $Root "ledger/artifacts/$artifactId.json") $artifact -Root $Root
            }
        }else{
            $run=New-AgentRun -Root $Root -Purpose "Task checkpoints: $Id" -Creator 'task-state' -TaskId $Id -Now $Now
            $runId=$run.id;$base="$($run.path)/task"
            $artifact=Register-AgentArtifact -Root $Root -RunId $runId -Path $base -Category task -Purpose "Immutable revisions for $Id" -Dependencies @($dependencies|Sort-Object -Unique) -RuntimeLock $guard
            $artifactId=$artifact.id
        }
        $relative="$base/revision-$($state.revision).json"
        Write-AgentJson (Resolve-SafePath $Root $relative) $state -NoClobber -Root $Root
        Write-AgentJson $pointerPath @{schema_version='agents-task-pointer/v6';id=$Id;revision=$state.revision;path=$relative;
            sha256=(Get-AgentHash (Resolve-SafePath $Root $relative));run_id=$runId;artifact_id=$artifactId;base_path=$base;status=$state.status} -Root $Root
        if($Complete) { $null=Complete-AgentRun -Root $Root -RunId $runId -Now $Now -RuntimeLock $guard }
        return Resume-AgentTask $Root $Id
    } finally { if($guard){Exit-RuntimeLock $guard};Exit-RuntimeLock $lock }
}

function Assert-ActionHistory($Old,$InputData){
    foreach($action in $old.external_actions|Where-Object status -EQ 'completed') {
        $matching=@($InputData.external_actions|Where-Object id -EQ $action.id)
        if($matching.Count -ne 1 -or (ConvertTo-AgentCanonicalJson $matching[0]) -cne (ConvertTo-AgentCanonicalJson $action)) { throw 'Completed external action history cannot be rewritten.' }
    }
}
function Update-TaskIndex([string]$Root){
    $index=@{schema_version='agents-task-index/v6';candidates=@(Get-TaskCandidates $Root)}
    Write-AgentJson (Get-RuntimePath $Root 'state/task-index.json') $index -Root $Root
    return $index
}
