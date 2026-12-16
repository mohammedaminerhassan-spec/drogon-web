$ErrorActionPreference = "Continue"
# Obtain the GitHub token from the user's git credential store (not stored on disk)
$credRaw = "protocol=https`nhost=github.com`n`n" | git credential fill
$token = ($credRaw | Select-String "^password=").Line.Substring(9)
$hdr = @{ Authorization = "Bearer $token"; Accept = "application/vnd.github+json"; "User-Agent" = "opencode" }
$repo = "https://api.github.com/repos/mohammedaminerhassan-spec/drogon-web"
for ($i = 0; $i -lt 60; $i++) {
    try {
        $r = Invoke-RestMethod -Uri "$repo/actions/runs?per_page=15" -Headers $hdr
        $run = $r.workflow_runs | Where-Object {
            $_.path -eq ".github/workflows/drogon-web-ci.yml" -and
            $_.head_sha.StartsWith("ec36523")
        } | Select-Object -First 1
        if ($run) {
            Write-Host "poll $i : run $($run.id): status=$($run.status) conclusion=$($run.conclusion)"
            if ($run.status -eq "completed") {
                $jobs = Invoke-RestMethod -Uri "$repo/actions/runs/$($run.id)/jobs?per_page=30" -Headers $hdr
                foreach ($j in $jobs.jobs) {
                    $failedSteps = ($j.steps | Where-Object { $_.conclusion -eq "failure" } | ForEach-Object { $_.name }) -join ", "
                    Write-Host "JOB | $($j.name) | $($j.conclusion)$(if ($failedSteps) { " | FAILED STEPS: $failedSteps" })"
                }
                Write-Host "RUN_COMPLETED run_id=$($run.id) conclusion=$($run.conclusion)"
                exit 0
            }
        }
        else {
            Write-Host "poll $i : no run yet for ec36523"
        }
    }
    catch {
        Write-Host "poll $i : error $_"
    }
    Start-Sleep -Seconds 75
}
Write-Host "POLL_TIMEOUT"
exit 1
