. "$PSScriptRoot/agent-sources.ps1"

function Get-CheckIds([string]$Role,[string]$Profile,[string[]]$Paths){
    $full=$Profile -eq 'Checkpoint'
    $names=$Paths -join '|'
    'syntax';'json-schema'
    if($full -or $names -match 'scripts/|bin/|\.agents/|docs/agents/|schemas/|AGENTS.md'){ 'ownership' }
    if($full -or $names -match 'memory|knowledge|AGENTS\.md|agents/decisions|runtime-policy|reviews/'){ 'knowledge' }
    if($full -or $names -match 'sources\.|agent-sources|reviews/'){ 'sources' }
    if($full){'runtime'}
    if($Role -eq 'Provider'){
        if($full -or $names -match 'plugins/|schemas/|\.agents/skills/|scripts/|docs/(agents|runbooks|templates)/|agents\.json|AGENTS\.md|bin/'){ 'distribution' }
        if($full){'core';'maintenance';'deployment';'migration';'hooks';'marketplace';'package'}
    }
    'diff'
}
function Get-ProductChecks([string]$Root,[string]$Profile,[string[]]$Selected){
    $wrappers=(Get-ProjectSettings $Root).consumer_checks
    $seen=@{}
    foreach($check in $wrappers){
        $path=$check.path
        $seen[$path]=1+[int]$seen[$path]
        $id="product:$path"
        if($seen[$path] -gt 1){$id+=":$($seen[$path])"}
        $take=$Profile -eq 'Checkpoint' -or '.agents/config.json' -in $Selected -or $path -in $Selected -or
            ($Selected.Count -and (-not $check.Contains('paths') -or -not $check.paths.Count))
        if(-not $take -and $check.Contains('paths')){
            foreach($glob in $check.paths){
                $pattern=$glob.Replace('\','/')
                if(@($Selected|Where-Object {$_ -like $pattern}).Count){$take=$true;break}
            }
        }
        if($take){@{id=$id;path=$path;arguments=@($check.arguments)}}
    }
}
function Get-DirtyPaths([string]$Root){
    Invoke-AgentGit $Root @('diff','--no-renames','--name-only')
    Invoke-AgentGit $Root @('diff','--cached','--no-renames','--name-only')
    Invoke-AgentGit $Root @('ls-files','--others','--exclude-standard')
}
function Get-WorkPlan([string]$Root,[string]$Role,[string[]]$Paths,[string]$Objective,[string]$Acceptance,[string]$Profile='Changed'){
    $identity=$null;$products=@()
    if($Role -eq 'Plugin'){
        $all=@(Get-DeploymentEntries $Root | ForEach-Object source)
        $selected=$all
        $checks=@('payload','target-preview')
    }else{
        $identity=Get-AgentIdentity $Root
        $all=if($Role -eq 'Provider'){
            $except=(Read-AgentJson (Join-Path $Root 'agents.json')).release_evidence
            @(Get-AgentFiles $Root|Where-Object {$_ -ne $except})
        }else{
            $owned=Read-AgentJson (Resolve-SafePath $Root '.agents/managed.json') (Get-AgentAsset $Root 'schemas/managed.schema.json')
            $memory='.agents/memory/entries'
            $options=@('ls-files','--cached')
            if([IO.Directory]::Exists((Resolve-SafePath $Root $memory))){$options+=@('--others','--exclude-standard')}
            @($owned.files.path)+@('.agents/managed.json','.agents/config.json')+@(Invoke-AgentGit $Root ($options+@('--',$memory)))
        }
        $selected=@(if($Profile -eq 'Checkpoint'){$all}
            elseif($Paths.Count){
                foreach($path in $Paths){
                    $absolute=Resolve-SafePath $Root ($path.Replace('\','/'))
                    [IO.Path]::GetRelativePath($Root,$absolute).Replace('\','/')
                }
            }else{Get-DirtyPaths $Root})
        $selected=@($selected|Sort-Object -Unique -CaseSensitive)
        foreach($p in $selected){$null=Resolve-SafePath $Root $p}
        $checks=@(Get-CheckIds $Role $Profile $selected)
        if($selected.Count -and 'knowledge' -notin $checks){
            try{
                $sources=@(Get-KnowledgeInputs $Root)
                if(@($selected|Where-Object {$_ -in $sources}).Count){$checks+='knowledge'}
            }catch{$checks+='knowledge'}
        }
        if($Role -eq 'Consumer'){
            $products=@(Get-ProductChecks $Root $Profile $selected)
            $checks+=@($products|ForEach-Object id)
        }
    }
    $boundary=@($selected)
    if($Profile -eq 'Changed' -and 'knowledge' -in $checks){
        $boundary+=@($all|Where-Object {$_ -like '.agents/memory/entries/*.json'})
    }
    if($products.Count){
        # The Git identity covers clean tracked files. Hash only outstanding edits
        # and new files as well, so a wrapper cannot silently change the inputs.
        $boundary+=@($products|ForEach-Object path)
        if($Profile -eq 'Checkpoint' -or $Paths.Count){$boundary+=@(Get-DirtyPaths $Root)}
    }
    if($Role -eq 'Plugin'){$boundary=@($selected|ForEach-Object {$_ -replace '^\.agents/skills/','skills/'})}
    if($Profile -eq 'Changed' -and $Role -ne 'Plugin'){
        $boundary+=@($all|Where-Object {$_ -match '^(?:\.agents/)?(scripts|schemas|docs/agents)/|^agents\.json$|^\.agents/(config|managed)\.json$'})
    }
    $inputs=@($boundary|Sort-Object -Unique -CaseSensitive)
    $plan=[ordered]@{schema_version='agents-plan/v6';role=$Role;command_version=(Get-AgentVersion $Root);root=$Root;profile=$Profile
        objective=$Objective;acceptance=@('Only approved files change','Required checks have a persisted receipt')+@($Acceptance|Where-Object {$_})
        selected_paths=@($selected);inputs=$inputs;checks=$checks
        source_digest=(Get-SourceDigest $Root $inputs);identity=$identity
        side_effects=@('Read-only preview','Validation creates registered receipts and disposable test fixtures','Deploy, cleanup and publication require distinct actions')
        receipt_directory='.agents/runtime/runs';status='planned'}
    $plan.digest=Get-TextHash (ConvertTo-AgentCanonicalJson $plan)
    return $plan
}
function Get-HostContract {
    return [ordered]@{powershell=$PSVersionTable.PSVersion.ToString();git=[string](& git --version);os=[Runtime.InteropServices.RuntimeInformation]::OSDescription}
}
function Get-CommandContract([string]$Root){
    return Get-SourceDigest $Root @('scripts/agents.ps1','scripts/agent-checks.ps1','schemas/validation-report.schema.json'|ForEach-Object {
        [IO.Path]::GetRelativePath($Root,(Get-AgentAsset $Root $_)).Replace('\','/')
    })
}
function Test-ContractFiles([string]$Root,[string[]]$Paths){
    $names=@{'knowledge'='knowledge';'task'='task-state';'managed'='managed';'sources'='sources';'project'='project';'deployment'='deployment';'validation'='validation-report';'artifact'='runtime-artifact';'runtime-policy'='runtime-policy';'runtime-evidence'='release-evidence';'project-decision'='project-decision';'config'='config'}
    foreach($p in $Paths|Where-Object {$_ -like '*.json'}){
        $file=Resolve-SafePath $Root $p
        $obj=Read-AgentJson $file
        # Earlier archives reused contract names. Parse them without treating them as live evidence.
        if($p.StartsWith('docs/history/')){continue}
        if($obj -is [Collections.IDictionary] -and $obj.Contains('schema_version') -and $obj.schema_version -match '^agents-([\w-]+)/v6$'){
            $key=$names[$Matches[1]]
            if(-not $key){throw "Unknown contract: $p"}
            $null=Read-AgentJson $file (Get-AgentAsset $Root "schemas/$key.schema.json")
        }
    }
}
function Get-CheckCommand([string]$Profile,[string]$Check){
    if($Check -in 'core','maintenance','deployment','migration','hooks','marketplace'){return "pwsh -NoProfile -File tests/test-workflow.ps1 -Suite $Check"}
    if($Check -eq 'distribution'){return 'agents package check'}
    if($Check -eq 'package'){return 'agents package'}
    if($Check.StartsWith('product:')){return "pwsh -NoProfile -File $($Check.Substring(8) -replace ':\d+$','')"}
    return "agents validate $($Profile.ToLowerInvariant())"
}
function Invoke-AgentChecks([string]$Root,[string]$Role,[string]$Profile,[string[]]$Paths){
    $start=[DateTimeOffset]::UtcNow
    $run=New-AgentRun $Root "$Role $Profile" 'validate'
    $asset=Register-AgentArtifact $Root $run.id "$($run.path)/validation" validation 'Check results and diagnostics'
    $receipt="$($asset.path)/report.json"
    $rows=[Collections.Generic.List[object]]::new()
    $passed=$false;$stop=$false;$review=$false
    $inputHash=Get-TextHash '';$clean=$false;$sha='';$selected=@();$contract=Get-CommandContract $Root
    try{
        $plan=Get-WorkPlan $Root $Role $Paths '' '' $Profile
        $sha=$plan.identity.head
        $clean=@(Invoke-AgentGit $Root @('status','--porcelain','--untracked-files=all')).Count -eq 0
        $inputHash=$plan.source_digest;$selected=$plan.selected_paths
        $existing=@($selected|Where-Object {[IO.File]::Exists((Resolve-SafePath $Root $_))})
        if($Role -eq 'Consumer'){$consumerPaths=(Read-AgentJson (Join-Path $Root '.agents/managed.json')).files.path;$existing=@($existing|Where-Object {$_ -in $consumerPaths -or $_ -like '.agents/*'})}
        $products=@{}
        if($Role -eq 'Consumer'){foreach($item in Get-ProductChecks $Root $Profile $selected){$products[$item.id]=$item}}
        foreach($check in $plan.checks){
            $watch=[Diagnostics.Stopwatch]::StartNew();$details=@();$result='passed';$code=0
            try{
                switch($check){
                    syntax {
                        foreach($path in $existing|Where-Object {$_ -like '*.ps1'}){
                            $err=$null;$tokens=$null
                            $null=[Management.Automation.Language.Parser]::ParseFile((Resolve-SafePath $Root $path),[ref]$tokens,[ref]$err)
                            if($err.Count){throw "Parse failed $path $($err.Message -join ', ')"}
                        }
                    }
                    json-schema { Test-ContractFiles $Root $existing }
                    ownership {if($Role -eq 'Provider'){$null=@(Get-DeploymentEntries $Root)}else{$null=Assert-Consumer $Root}}
                    knowledge {
                        $memory=Get-ProjectKnowledge $Root
                        if($memory.gaps.Count){throw ($memory.gaps -join ', ')}
                        $details=@("verified=$($memory.entries.Count)")
                    }
                    sources {$sources=Get-SourceReview $Root;$result=$sources.status;$details=$sources.details}
                    runtime {
                        $inventory=Get-RuntimeInventory $Root
                        if($inventory.issues.Count -or $inventory.unknown.Count){throw "Unknown or interrupted runtime: $($inventory.unknown) $($inventory.issues)"}
                        $details=@('Ownership inventory passed')
                    }
                    distribution {. "$PSScriptRoot/package-plugin.ps1";$null=Sync-AgentPlugin $Root -Check}
                    package {
                        . "$PSScriptRoot/package-plugin.ps1"
                        $first=New-AgentPackage $Root
                        $again=New-AgentPackage $Root
                        if(($first.artifacts.sha256 -join ':') -ne ($again.artifacts.sha256 -join ':')){throw 'Nondeterministic package.'}
                        $details=@($first.artifacts.sha256)
                    }
                    diff {
                        $null=Invoke-AgentGit $Root @('diff','--check')
                        $null=Invoke-AgentGit $Root @('diff','--cached','--check')
                    }
                    default {
                        if($check.StartsWith('product:')){
                            $wrapper=$products[$check]
                            $scriptFile=Resolve-SafePath $Root $wrapper.path
                            $testArgs=@($wrapper.arguments)
                            $code=Invoke-AgentChild $Root $run.id {
                                # Product stdout and stderr may contain customer data.
                                & pwsh -NoProfile -NonInteractive -File $scriptFile @testArgs *> $null
                                $LASTEXITCODE
                            }
                            if($code -ne 0){$result='failed';$stop=$true}
                            $details=@("Project wrapper exited $code. Output omitted. Inspect the reviewed wrapper locally.")
                        }else{
                            $scriptFile=Resolve-SafePath $Root 'tests/test-workflow.ps1'
                            $testArgs=@('-Suite',$check)
                            $details=@(Invoke-AgentChild $Root $run.id {
                                $out=@(& pwsh -NoProfile -File $scriptFile @testArgs 2>&1)
                                if($LASTEXITCODE){throw ($out -join [char]10)}
                                $out|ForEach-Object {[string]$_}
                            })
                        }
                    }
                }
                if($result -eq 'needs_review'){$review=$true;$code=3}
            }catch{$result='failed';$details=@($_.Exception.Message);$stop=$true;$code=1}
            $rows.Add([ordered]@{id=$check;command=(Get-CheckCommand $Profile $check);result=$result;exit_code=$code;duration_ms=[int]$watch.ElapsedMilliseconds;retry_count=0;details=@($details)})
        }
        $after=Get-WorkPlan $Root $Role $Paths '' '' $Profile
        if($after.digest -ne $plan.digest){$clean=$false;throw 'Source or Git identity changed during validation.'}
        $passed=-not $stop
    }catch{
        $clean=$false
        $rows.Add(@{id='integrity';command='check input consistency';result='failed';exit_code=1;duration_ms=0;retry_count=0;details=@($_.Exception.Message)})
    }
    $report=[ordered]@{schema_version='agents-validation/v6';run_id=$run.id;receipt_path=$receipt;started_utc=$start.ToString('o');finished_utc=[DateTimeOffset]::UtcNow.ToString('o')
        scope=$Role;profile=$Profile;input_digest=$inputHash;paths=$selected;host=(Get-HostContract);contract=$contract;source_commit=$sha;clean=$clean;checks=@($rows.ToArray())
        result=$(if(-not $passed){'failed'}elseif($review){'needs_review'}else{'passed'});passed=($passed -and -not $review);release_ready=$false;require_release_ready=$false}
    $schema=Get-AgentAsset $Root 'schemas/validation-report.schema.json'
    $full=Resolve-SafePath $Root $receipt
    try{
        Write-AgentJson $full $report -Root $Root -NoClobber
        $saved=Read-AgentJson $full $schema
        if((ConvertTo-AgentCanonicalJson $saved) -cne (ConvertTo-AgentCanonicalJson $report)){throw 'Receipt persistence mismatch.'}
    }catch{$passed=$false;throw}
    finally{$null=Complete-AgentRun $Root $run.id $(if($passed){'completed'}else{'failed'})}
    return $saved
}
