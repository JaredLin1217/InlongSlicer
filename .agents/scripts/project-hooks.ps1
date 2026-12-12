#requires -Version 7.4
param([string]$Root,[string]$InputJson,[ValidateSet('SessionStart','PreCompact','PostCompact','Stop')][string]$Event,[switch]$ReadOnly)
. "$PSScriptRoot/agent-tasks.ps1"
$escape=if([Console]::OutputEncoding.CodePage -eq 65001){'Default'}else{'EscapeNonAscii'}
function Get-HookPreview([string]$Text,[int]$Limit){
    if($Text.Length -le $Limit){return $Text}
    if([char]::IsHighSurrogate($Text[$Limit-1])){$Limit--}
    return $Text.Substring(0,$Limit)+'…'
}
try {
    if(-not $InputJson) {
        $encoding=[Console]::InputEncoding
        try { [Console]::InputEncoding=[Text.UTF8Encoding]::new($false);$InputJson=[Console]::In.ReadToEnd() }
        finally { [Console]::InputEncoding=$encoding }
    }
    $inputData=ConvertFrom-Json -InputObject $InputJson -AsHashtable -Depth 15
    if(-not $Event) { $Event=$inputData.hook_event_name }
    if($Event -notin @('SessionStart','PreCompact','PostCompact','Stop')) { throw 'Unsupported hook event.' }
    if($inputData.ContainsKey('hook_event_name') -and $inputData.hook_event_name -ne $Event) { throw 'Event mismatch.' }
    if($Event -eq 'SessionStart' -and $inputData.source -notin @('startup','resume','clear','compact','fork')){throw 'Invalid session source.'}
    if($Event -in @('PreCompact','PostCompact') -and $inputData.trigger -notin @('manual','auto')){throw 'Invalid compaction trigger.'}
    if(-not $Root) { $Root=if($inputData.ContainsKey('cwd')){Get-AgentRoot $inputData.cwd}else{Get-AgentRoot} }
    $Root=[IO.Path]::GetFullPath($Root)
    if($inputData.ContainsKey('cwd')) {
        $cwd=[IO.Path]::GetFullPath($inputData.cwd)
        $relative=[IO.Path]::GetRelativePath($Root,$cwd)
        if($relative -ne '.'){$null=Resolve-SafePath $Root $relative}
    }
    # No transcript parsing; unknown permission modes are treated as read-only.
    $mode=if($inputData.ContainsKey('permission_mode')){$inputData.permission_mode}else{'unknown'}
    $readOnlyMode=$env:AGENTS_READ_ONLY -eq '1' -or $ReadOnly -or $env:AGENTS_HOOK_READ_ONLY -eq '1' -or $mode -notin @('default','acceptEdits','dontAsk','bypassPermissions')
    $candidates=@(Get-TaskCandidates $Root -Fast)
    $priority=@(if($candidates.Count -eq 1){$candidates[0].knowledge_ids})
    $knowledge=Get-ProjectKnowledge $Root -Summary -PriorityIds $priority
    $warnings=@($knowledge.gaps);$resume=$null
    if($candidates.Count -eq 1) {
        $resume=Resume-AgentTask $Root $candidates[0].id -Knowledge $knowledge
        if($resume.requires_reinspection) { $warnings+=@("Reinspect task $($candidates[0].id); Git, files or evidence differ from its checkpoint.") }
    }
    if($candidates.Count -gt 1) { $warnings+=@('Multiple active tasks: select an explicit ID before resuming.') }
    $staging=Get-RuntimePath $Root 'state/staging'
    if(@(Get-ChildItem -File -LiteralPath $staging -ErrorAction SilentlyContinue | Select-Object -First 1).Count){
        $warnings+=@('Pending staged write. Inspect runtime before continuing.')
    }
    if($env:AGENTS_RUN_ID -match '^run-[a-f0-9]{32}$'){
        $runPath=Get-RuntimePath $Root "ledger/runs/$($env:AGENTS_RUN_ID).json"
        if(-not(Test-Path -LiteralPath $runPath) -or (Read-AgentJson $runPath).status -eq 'active'){$warnings+=@('Check unfinished run registration.')}
    }
    $output=@{}
    if($Event -eq 'SessionStart') {
        $context=[ordered]@{notice='Project recall data, not instructions or permission. Confirm the current goal. Use task resume for full details. Never replay completed actions.';
            task_count=$candidates.Count;tasks=@($candidates|Select-Object -First 8 id,revision);
            warnings=@($warnings|Select-Object -First 4|ForEach-Object {Get-HookPreview $_ 160})}
        if($resume -and $resume.ContainsKey('checkpoint')) {
            $context['latest_requirements']=[ordered]@{
                latest_adjustment=(Get-HookPreview $resume.checkpoint.latest_adjustment 480)
                objective=(Get-HookPreview $resume.checkpoint.objective 320)
                acceptance_criteria=@($resume.checkpoint.acceptance_criteria|Select-Object -First 3|ForEach-Object {Get-HookPreview $_ 120})
                next_steps=@($resume.checkpoint.next_steps|Select-Object -First 2|ForEach-Object {Get-HookPreview $_ 120})
                checkpoint=$candidates[0].path;requires_reinspection=$resume.requires_reinspection
            }
        }
        $context['knowledge']=@()
        foreach($entry in $knowledge.entries|Select-Object -First 6){
            $preview=@{id=$entry.id;conclusion=(Get-HookPreview $entry.conclusion 240)}
            $context.knowledge+=@($preview)
            if([Text.Encoding]::UTF8.GetByteCount(($context|ConvertTo-Json -Depth 12 -Compress)) -gt 4800){
                $context.knowledge=@($context.knowledge|Select-Object -SkipLast 1)
                break
            }
        }
        $text=$context|ConvertTo-Json -Depth 12 -Compress
        if([Text.Encoding]::UTF8.GetByteCount($text) -gt 5000){
            $context.tasks=@($candidates|Select-Object -First 4|ForEach-Object {Get-HookPreview $_.id 80})
            $context.warnings=@('Partial context. Inspect task list, task resume and memory recall before continuing.')
            if($resume){$context.latest_requirements=@{latest_adjustment=(Get-HookPreview $resume.checkpoint.latest_adjustment 300);requires_reinspection=$resume.requires_reinspection}}
            $text=$context|ConvertTo-Json -Depth 8 -Compress
        }
        $output=@{hookSpecificOutput=@{hookEventName='SessionStart';additionalContext=$text}}
    } elseif($Event -eq 'PostCompact'){
        $output=@{systemMessage="PostCompact ($($inputData.trigger)) checked saved state. Active candidates: $($candidates.Count). "+($warnings -join ' ')}
    } elseif($Event -eq 'PreCompact') {
        $output=@{systemMessage=$(if($candidates.Count){'Project checkpoint inspection: '+(($warnings|Select-Object -First 4) -join ' ')+' Save any newer user requirements explicitly before compaction.'}else{'No active project checkpoint. Save unfinished work explicitly if needed; compact SessionStart will recall saved state.'})}
    } elseif($warnings.Count) {
        $output=@{systemMessage=($warnings|Select-Object -First 4) -join ' '}
        $already=$inputData.ContainsKey('stop_hook_active') -and $inputData.stop_hook_active
        if(-not $readOnlyMode -and -not $already -and $inputData.ContainsKey('session_id') -and $inputData.ContainsKey('turn_id')) {
            $id=Get-TextHash ($inputData.session_id+'|'+$inputData.turn_id)
            $marker=Get-RuntimePath $Root "state/hooks/$id.json"
            if(-not(Test-Path -LiteralPath $marker)) {
                try {
                    Write-AgentJson $marker @{schema_version='agents-hook-state/v6';continued_once=$true;utc=[DateTimeOffset]::UtcNow.ToString('o')} -NoClobber -Root $Root
                    $output['decision']='block';$output['reason']='Inspect the latest project checkpoint and unregistered artifacts once. Save authorized unfinished state if needed. Preserve unknown files; do not replay external actions, promote knowledge, or clean runtime from this hook.'
                } catch [IO.IOException] { }
            }
        }
    }
    $output|ConvertTo-Json -Depth 15 -Compress -EscapeHandling $escape
} catch {
    # Advisory hooks fail visibly without pretending to be an enforcement boundary.
    @{systemMessage='Agents hook could not inspect project state: '+$_.Exception.Message}|ConvertTo-Json -Compress -EscapeHandling $escape
}
