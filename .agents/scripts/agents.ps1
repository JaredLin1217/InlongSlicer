#requires -Version 7.4
# Parse the documented command grammar here so binding failures also return JSON.
Set-StrictMode -Version Latest
$ErrorActionPreference='Stop'
$command='help';$verb='';$exitCode=0
$escape=if([Console]::OutputEncoding.CodePage -eq 65001){'Default'}else{'EscapeNonAscii'}
try {
    . "$PSScriptRoot/agent-deployment.ps1"
    . "$PSScriptRoot/agent-sources.ps1"
    . "$PSScriptRoot/agent-checks.ps1"
    $grammar=[ordered]@{
        help=@{''=''}
        doctor=@{''=''}
        plan=@{''='Path Objective Acceptance'}
        validate=@{changed='Path Scope';checkpoint='Scope RequireReleaseReady'}
        sources=@{check='';compare=''}
        memory=@{recall='Query Module Tag File Scope Expand VerifyOfficial';recheck='VerifyOfficial';promote='InputPath Automatic VerifyOfficial';retract='InputPath VerifyOfficial';index='';export='Query Module Tag File Scope'}
        task=@{list='';resume='Id';save='InputPath ExpectedRevision';complete='InputPath ExpectedRevision';reconcile='Id InputPath ExpectedRevision ExpectedDigest Reason';index=''}
        runtime=@{create='Purpose TaskId';register='RunId Path Category Purpose Dependencies RetainReasons';complete='RunId Status';list='Expand';'plan-cleanup'='Id';cleanup='InputPath ExpectedDigest';retire='Id Reason';reconcile='Id ExpectedDigest Reason'}
        deploy=@{install='TargetPath Apply DryRun ExpectedDigest';upgrade='TargetPath Apply DryRun ExpectedDigest';migrate='TargetPath Apply DryRun ExpectedDigest';uninstall='TargetPath Apply DryRun ExpectedDigest';rollback='TargetPath Apply DryRun ExpectedDigest Id'}
        package=@{''='';sync='';check=''}
        release=@{capture='InputPath';verify='RequireReleaseReady'}
    }
    $tokens=@($args)
    if($tokens.Count){$command=([string]$tokens[0]).ToLowerInvariant()}
    if($command -in '--help','-h','-help'){$command='help'}
    $i=1
    if($tokens.Count -gt 1 -and $tokens[1] -notlike '-*'){$verb=([string]$tokens[1]).ToLowerInvariant();$i++}
    if(-not $grammar.Contains($command) -or -not $grammar[$command].Contains($verb)){throw "Unsupported command: $command $verb"}
    $allowed=@('Root','Json','ReadOnly')+@($grammar[$command][$verb] -split ' ')
    $options=@{}
    while($i -lt $tokens.Count){
        $key=[string]$tokens[$i];$i++
        if($key -notmatch '^--?[A-Za-z][A-Za-z-]*$'){throw "Expected option, got $key."}
        $key=$key.Replace('-','')
        if($key -notin $allowed -or $options.Contains($key)){throw "Unknown or duplicate option: $key"}
        if($key -in 'Json','ReadOnly','Apply','DryRun','Expand','VerifyOfficial','Automatic','RequireReleaseReady'){
            $options[$key]=$true
        }else{
            if($i -ge $tokens.Count -or [string]::IsNullOrWhiteSpace($tokens[$i]) -or $tokens[$i] -like '-*'){throw "Missing value: $key"}
            $options[$key]=[string]$tokens[$i];$i++
        }
    }
    foreach($opt in 'Root','ReadOnly','Apply','DryRun','Expand','VerifyOfficial','Automatic','RequireReleaseReady','TargetPath','ExpectedDigest','Id','Path','InputPath','Scope','Objective','Acceptance','ExpectedRevision','Reason'){
        if(-not $options.Contains($opt)){$options[$opt]=$null}
    }
    $toolRoot=Split-Path -Parent $PSScriptRoot
    if((Split-Path -Leaf $toolRoot) -eq '.agents'){$toolRoot=Split-Path -Parent $toolRoot}
    $root=if($options.Root){[IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetFullPath($options.Root))}else{$toolRoot}
    $role=Get-AgentRole $root
    $readOnly=$options.ReadOnly -or $env:AGENTS_READ_ONLY -eq '1'
    $inspect=$command -in 'help','doctor','plan','sources' -or
        ($command -eq 'deploy' -and -not $options.Apply) -or
        ($command -eq 'memory' -and $verb -in 'recall','export','recheck') -or
        ($command -eq 'task' -and $verb -in 'list','resume') -or
        ($command -eq 'runtime' -and ($verb -in 'list','plan-cleanup' -or ($verb -eq 'reconcile' -and -not $options.Id))) -or
        ($command -eq 'package' -and $verb -eq 'check') -or ($command -eq 'release' -and $verb -eq 'verify')
    if($readOnly -and -not $inspect){throw 'Read-only execution prohibits this action.'}
    if($role -eq 'Plugin' -and $command -notin 'help','doctor','deploy','plan','sources'){throw 'Use -Root with a managed project for this operation.'}
    if($command -eq 'deploy' -and $verb -eq 'rollback' -and -not $options.Id){throw 'Rollback requires an explicit transaction Id.'}
    if($role -ne 'Provider' -and $command -in 'release','package'){throw 'Distribution commands require the Provider.'}
    if($role -eq 'Consumer' -and $command -eq 'deploy'){throw 'Use the installed plugin or Provider to change a deployment.'}
    $version=Get-AgentVersion $root
    $paths=@($options.Path -split ','|Where-Object {$_})
    $inputPath=$options.InputPath
    $result=switch($command){
        help {
            [ordered]@{name='Agents';version=$version;role=$role;commands=$grammar;options='-Root -Json -ReadOnly';exit_codes=@{'0'='success';'1'='check failed';'2'='invalid or blocked';'3'='review needed'}
                stores=@{rules='AGENTS.md';knowledge='.agents/memory/entries';state='.agents/runtime'}}
        }
        doctor {
            $writable=$null;$repo=$null
            if($role -ne 'Plugin'){
                $repo=Get-AgentIdentity $root
                $writable=Test-AgentAccess $root
                if($role -eq 'Consumer'){$null=Assert-Consumer $root}
            }
            if($role -ne 'Consumer'){$null=@(Get-DeploymentEntries $root)}
            if($role -eq 'Plugin'){
                $m=Read-AgentJson (Join-Path $root 'plugin.json') (Get-AgentAsset $root 'schemas/plugin.schema.json')
                if($m.version -ne $version){throw 'Inconsistent plugin version.'}
            }
            $git=[string](& git --version)
            if($LASTEXITCODE){throw 'Git unavailable.'}
            if($writable -eq $false){$exitCode=3}
            $health=[ordered]@{schema_version='agents-doctor/v6';status=$(if($exitCode){'needs_review'}else{'ready'});root=$root;role=$role;version=$version;git=$git;repository=$repo;powershell=$PSVersionTable.PSVersion.ToString();writable=$writable;telemetry='disabled'}
            if($role -eq 'Consumer'){
                $health.project_checks=(Get-ProjectSettings $root).consumer_checks.Count
                if(-not $health.project_checks){$health.coverage='Governance only. Register reviewed project checks in .agents/config.json.'}
            }
            $health
        }
        plan {Get-WorkPlan $root $role $paths $options.Objective $options.Acceptance}
        sources {Get-SourceReview $root -Online:($verb -eq 'compare')}
        validate {
            if($options.Scope -and $options.Scope -ne $role){throw 'Scope does not match project.'}
            if($options.RequireReleaseReady){
                if($role -ne 'Provider'){throw 'Provider evidence required.'}
                . "$PSScriptRoot/agent-release.ps1"
                Test-ReleaseGate $root
            }else{Invoke-AgentChecks $root $role ([Globalization.CultureInfo]::InvariantCulture.TextInfo.ToTitleCase($verb)) $paths}
        }
        deploy {
            if(-not $options.TargetPath -or ($options.Apply -and $options.DryRun) -or ($options.ExpectedDigest -and -not $options.Apply)){throw 'Supply TargetPath and either DryRun or Apply with ExpectedDigest.'}
            Invoke-Deployment $root $options.TargetPath $verb $options.Id $options.ExpectedDigest -Apply:([bool]$options.Apply)
        }
        memory {
            if($verb -in 'promote','retract'){
                if(-not $inputPath){throw 'InputPath required.'}
                Publish-ProjectKnowledge -Root $root -InputPath $inputPath -Action $verb -Automatic:([bool]$options.Automatic) -VerifyOfficial:([bool]($options.VerifyOfficial -or $options.Automatic))
                Update-KnowledgeIndex $root
            }elseif($verb -eq 'index'){Update-KnowledgeIndex $root}
            else{
                $filter=@{}
                foreach($term in 'Query','Module','Tag','File'){if($options[$term]){$filter[$term]=@($options[$term] -split ',')}}
                $recall=Get-ProjectKnowledge -Root $root @filter -Scope $options.Scope -Expand:([bool]($options.Expand -or $verb -eq 'export')) -VerifyOfficial:([bool]$options.VerifyOfficial)
                if($verb -eq 'recheck' -and $recall.gaps.Count){$exitCode=3}
                $recall
            }
        }
        task {
            if($verb -in 'save','complete','reconcile'){
                if(-not $inputPath -or $options.ExpectedRevision -notmatch '^\d+$'){throw 'ExpectedRevision and InputPath required.'}
                if($verb -eq 'reconcile'){Repair-AgentTaskPointer $root $options.Id $inputPath $options.ExpectedRevision $options.ExpectedDigest $options.Reason}
                else{Save-AgentTask $root (Read-AgentJson (Resolve-SafePath $root $inputPath)) $options.ExpectedRevision -Complete:($verb -eq 'complete')}
            }elseif($verb -eq 'index'){Update-TaskIndex $root}
            elseif($verb -eq 'resume'){Resume-AgentTask $root $options.Id}
            else{@{candidates=@(Get-TaskCandidates $root)}}
        }
        runtime {
            $params=@{Root=$root;Action=$verb.Replace('-','');ReadOnly=$readOnly}
            foreach($key in $options.Keys|Where-Object {$null -ne $options[$_] -and $_ -notin @('Root','Json','ReadOnly')}){
                $params[$key]=if($key -in 'Dependencies','RetainReasons'){@($options[$key] -split ',')}else{$options[$key]}
            }
            ConvertFrom-AgentJson ((& "$PSScriptRoot/runtime-artifacts.ps1" @params) -join [char]10)
        }
        package {
            . "$PSScriptRoot/package-plugin.ps1"
            if($verb){Sync-AgentPlugin $root -Check:($verb -eq 'check')}else{New-AgentPackage $root}
        }
        release {
            . "$PSScriptRoot/agent-release.ps1"
            if($verb -eq 'capture'){Save-ReleaseEvidence $root $inputPath}else{Test-ReleaseGate $root}
        }
    }
    if($result -is [Collections.IDictionary]){
        if($result.Contains('conflicts') -and $result.conflicts.Count){$exitCode=3}
        elseif($result['status'] -eq 'needs_review' -or $result['result'] -eq 'needs_review'){ $exitCode=3 }
        elseif($result.Contains('passed') -and -not $result.passed){$exitCode=1}
        elseif($command -eq 'runtime' -and ($result['issues'] -or $result['unknown'] -or $result['blocked'])){$exitCode=3}
    }
    ConvertTo-Json -InputObject $result -Depth 85 -Compress -EscapeHandling $escape
}catch{
    [ordered]@{schema_version='agents-error/v6';ok=$false;error_code='AGENTS_COMMAND_REJECTED';command=$command;subcommand=$verb;message=$_.Exception.Message;location=$_.InvocationInfo.ScriptLineNumber}|ConvertTo-Json -Compress -EscapeHandling $escape
    exit 2
}
exit $exitCode
