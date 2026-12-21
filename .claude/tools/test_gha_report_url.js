#!/usr/bin/env node
/**
 * URL rewrite for GitHub Actions job/run links → S3 json.html.
 * Run: node .claude/tools/test_gha_report_url.js
 */
const assert = require('assert');
const {
  parseGitHubActionsUrl,
  reportUrlFromGitHubRun,
} = require('./fetch_ci_report.js');

function parseCases() {
  const job = parseGitHubActionsUrl(
    'https://github.com/Altinity/ClickHouse/actions/runs/33510417733/job/99879463029'
  );
  assert.deepStrictEqual(job, {
    owner: 'Altinity',
    repo: 'ClickHouse',
    runId: '33510417733',
    jobId: '99879463029',
  });

  const run = parseGitHubActionsUrl(
    'https://github.com/Altinity/ClickHouse/actions/runs/33510417733'
  );
  assert.strictEqual(run.jobId, null);
  assert.strictEqual(run.runId, '33510417733');

  const withQuery = parseGitHubActionsUrl(
    'https://github.com/Altinity/ClickHouse/actions/runs/1/job/2?pr=9'
  );
  assert.strictEqual(withQuery.jobId, '2');

  assert.strictEqual(
    parseGitHubActionsUrl('https://github.com/Altinity/ClickHouse/pull/1'),
    null
  );
  assert.strictEqual(
    parseGitHubActionsUrl(
      'https://s3.amazonaws.com/altinity-build-artifacts/json.html?REF=x&sha=y'
    ),
    null
  );
}

function reportUrlCases() {
  const sha = 'c74cf78e4b081f6c696933974545e5041382bb48';
  const dispatch = {
    name: 'MasterCI',
    head_sha: sha,
    head_branch: 'rebase-cicd-v26.8.1.2041-lts',
    pull_requests: [],
  };
  assert.strictEqual(
    reportUrlFromGitHubRun('Altinity', dispatch, 'Stress test (amd_debug)'),
    'https://s3.amazonaws.com/altinity-build-artifacts/json.html'
      + `?REF=rebase-cicd-v26.8.1.2041-lts&sha=${sha}`
      + '&name_0=MasterCI&name_1=Stress%20test%20(amd_debug)'
  );
  assert.strictEqual(
    reportUrlFromGitHubRun('Altinity', dispatch, ''),
    'https://s3.amazonaws.com/altinity-build-artifacts/json.html'
      + `?REF=rebase-cicd-v26.8.1.2041-lts&sha=${sha}&name_0=MasterCI`
  );

  const prRun = {
    name: 'PR',
    head_sha: sha,
    head_branch: 'feature',
    pull_requests: [{ number: 2270 }],
  };
  assert.strictEqual(
    reportUrlFromGitHubRun('Altinity', prRun, 'Stateless tests (amd_debug, parallel)'),
    'https://s3.amazonaws.com/altinity-build-artifacts/json.html'
      + `?PR=2270&sha=${sha}&name_0=PR`
      + '&name_1=Stateless%20tests%20(amd_debug%2C%20parallel)'
  );

  assert.ok(
    reportUrlFromGitHubRun('ClickHouse', dispatch, 'x').startsWith(
      'https://s3.amazonaws.com/clickhouse-test-reports/json.html?'
    )
  );
}

parseCases();
reportUrlCases();
console.log('ok');
