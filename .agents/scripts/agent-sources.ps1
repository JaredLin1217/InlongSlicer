function Get-SourceReview([string]$Root,[switch]$Online) {
    $registry=Read-AgentJson (Get-AgentAsset $Root 'docs/agents/sources.json') (Get-AgentAsset $Root 'schemas/sources.schema.json')
    $seen=@{}
    $items=@(foreach($entry in $registry.sources){
        if($seen[$entry.id]){throw 'Duplicate source.'}
        $seen[$entry.id]=$true
        $checked=[DateTime]::ParseExact($entry.checked,'yyyy-MM-dd',[Globalization.CultureInfo]::InvariantCulture)
        $due=[DateTime]::ParseExact($entry.next_review_due,'yyyy-MM-dd',[Globalization.CultureInfo]::InvariantCulture)
        if($due -ne $checked.AddDays($entry.refresh_interval_days) -or $checked -gt [DateTime]::UtcNow.Date){throw 'Invalid source dates.'}
        $state=if($due -le [DateTime]::UtcNow.Date){'expired'}else{'current'}
        $live=$null
        if($Online){
            try{
                $uri=[uri]$entry.retrieved_url
                if($uri.Scheme -ne 'https' -or $uri.Host -notin @('developers.openai.com','platform.openai.com','learn.chatgpt.com') -or $uri.UserInfo -or -not $uri.IsDefaultPort){throw 'Unsupported official origin.'}
                $response=Invoke-WebRequest -Uri $entry.retrieved_url -MaximumRedirection 0 -TimeoutSec 20 -ErrorAction Stop
                $live=Get-TextHash ([string]$response.Content)
                if($live -ne $entry.content_sha256){$state='changed'}
            }catch{$state='unavailable'}
        }
        [ordered]@{id=$entry.id;url=$entry.retrieved_url;status=$state;expected=$entry.content_sha256;actual=$live;due=$entry.next_review_due}
    })
    $review=@($items|Where-Object status -ne current)
    return @{status=$(if($review.Count){'needs_review'}else{'passed'});online=[bool]$Online;sources=$items;details=@($review|ForEach-Object {"$($_.id) $($_.status)"})}
}
