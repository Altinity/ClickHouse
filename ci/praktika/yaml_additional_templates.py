class AltinityWorkflowTemplates:
    # Envs not defined in ci/defs/defs.py SECRETS
    # Braces must be escaped
    ADDITIONAL_GLOBAL_ENV = r"""  AWS_DEFAULT_REGION: ${{{{ secrets.AWS_DEFAULT_REGION }}}}
  CHECKS_DATABASE_HOST: ${{{{ secrets.CHECKS_DATABASE_HOST }}}}
  AZURE_STORAGE_KEY: ${{{{ secrets.AZURE_STORAGE_KEY }}}}
  AZURE_ACCOUNT_NAME: ${{{{ secrets.AZURE_ACCOUNT_NAME }}}}
  AZURE_CONTAINER_NAME: ${{{{ secrets.AZURE_CONTAINER_NAME }}}}
  AZURE_STORAGE_ACCOUNT_URL: "https://${{{{ secrets.AZURE_ACCOUNT_NAME }}}}.blob.core.windows.net/"
  ROBOT_TOKEN: ${{{{ secrets.ROBOT_TOKEN }}}}
  HETZNER_S3_ACCESS_KEY: ${{{{ secrets.HETZNER_S3_ACCESS_KEY }}}}
  HETZNER_S3_SECRET_KEY: ${{{{ secrets.HETZNER_S3_SECRET_KEY }}}}
"""
    # Additional pre steps for all jobs
    JOB_SETUP_STEPS = """
      - name: Setup
        uses: ./.github/actions/runner_setup
      - name: Docker setup
        uses: ./.github/actions/docker_setup
        with:
          test_name: "{JOB_NAME_GH}"
"""
    # Additional pre steps for config workflow job
    ADDITIONAL_CI_CONFIG_STEPS = r"""
      - name: Note report location to summary
        if: ${{ !failure() && env.AWS_ACCESS_KEY_ID && env.AWS_SECRET_ACCESS_KEY }}
        env:
          PR_NUMBER: ${{ github.event.pull_request.number || 0 }}
          COMMIT_SHA: ${{ github.event_name == 'pull_request' && github.event.pull_request.head.sha || github.sha }}
        run: |
          if [ "$PR_NUMBER" -eq 0 ]; then
            PREFIX="REFs/$GITHUB_REF_NAME/$COMMIT_SHA"
          else
            PREFIX="PRs/$PR_NUMBER/$COMMIT_SHA"
          fi
          REPORT_LINK=https://s3.amazonaws.com/${{ vars.S3_ARTIFACT_BUCKET }}/$PREFIX/$GITHUB_RUN_ID/ci_run_report.html
          echo "Workflow Run Report: [View Report]($REPORT_LINK)" >> $GITHUB_STEP_SUMMARY
"""
    # Additional jobs
    REGRESSION_HASH = "release"
    ALTINITY_JOBS = {
        "GrypeScan": r"""
  GrypeScanServer:
    needs: [config_workflow, docker_server_image]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.cache_success_base64, 'RG9ja2VyIHNlcnZlciBpbWFnZQ==') }}
    strategy:
      fail-fast: false
      matrix:
        suffix: ['', '-alpine']
    uses: ./.github/workflows/grype_scan.yml
    secrets: inherit
    with:
      docker_image: altinityinfra/clickhouse-server
      version: ${{ fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.version.string }}
      tag-suffix: ${{ matrix.suffix }}
  GrypeScanKeeper:
      needs: [config_workflow, docker_keeper_image]
      if: ${{ !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.cache_success_base64, 'RG9ja2VyIGtlZXBlciBpbWFnZQ==') }}
      uses: ./.github/workflows/grype_scan.yml
      secrets: inherit
      with:
        docker_image: altinityinfra/clickhouse-keeper
        version: ${{ fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.version.string }}
""",
        "RegressionPR": r"""
  RegressionTestsRelease:
<<<<<<< HEAD
    needs: [config_workflow, build_amd_release, stateless_tests_amd_debug_parallel]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (amd_release)"')}}
=======
    needs: [config_workflow, build_amd_binary, stateless_tests_amd_debug_parallel]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (amd_binary)"')}}
>>>>>>> 267dbda065b6 (Merge pull request #3112 from Altinity/fix/antalya-26.11/no-draft-ci-skip)
    uses: ./.github/workflows/regression.yml
    secrets: inherit
    with:
      runner_type: altinity-regression-tester
      commit: {REGRESSION_HASH}
      arch: release
      build_sha: ${{ github.event_name == 'pull_request' && github.event.pull_request.head.sha || github.sha }}
      timeout_minutes: 210
      workflow_config: ${{ needs.config_workflow.outputs.data }}
  RegressionTestsAarch64:
<<<<<<< HEAD
    needs: [config_workflow, build_arm_release, stateless_tests_arm_release_parallel]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'aarch64') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (arm_release)"')}}
=======
    needs: [config_workflow, build_arm_binary, stateless_tests_arm_binary_parallel]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'aarch64') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (arm_binary)"')}}
>>>>>>> 267dbda065b6 (Merge pull request #3112 from Altinity/fix/antalya-26.11/no-draft-ci-skip)
    uses: ./.github/workflows/regression.yml
    secrets: inherit
    with:
      runner_type: altinity-regression-tester-aarch64
      commit: {REGRESSION_HASH}
      arch: aarch64
      build_sha: ${{ github.event_name == 'pull_request' && github.event.pull_request.head.sha || github.sha }}
      timeout_minutes: 210
      workflow_config: ${{ needs.config_workflow.outputs.data }}
""",
        "Regression": r"""
  RegressionTestsRelease:
<<<<<<< HEAD
    needs: [config_workflow, build_amd_release]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (amd_release)"')}}
=======
    needs: [config_workflow, build_amd_binary]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (amd_binary)"')}}
>>>>>>> 267dbda065b6 (Merge pull request #3112 from Altinity/fix/antalya-26.11/no-draft-ci-skip)
    uses: ./.github/workflows/regression.yml
    secrets: inherit
    with:
      runner_type: altinity-regression-tester
      commit: {REGRESSION_HASH}
      arch: release
      build_sha: ${{ github.event_name == 'pull_request' && github.event.pull_request.head.sha || github.sha }}
      timeout_minutes: 210
      workflow_config: ${{ needs.config_workflow.outputs.data }}
  RegressionTestsAarch64:
<<<<<<< HEAD
    needs: [config_workflow, build_arm_release]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'aarch64') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (arm_release)"')}}
=======
    needs: [config_workflow, build_arm_binary]
    if: ${{  !cancelled() && !contains(needs.*.outputs.pipeline_status, 'failure') && !contains(needs.*.outputs.pipeline_status, 'undefined') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'regression') && !contains(fromJson(needs.config_workflow.outputs.data).workflow_config.custom_data.ci_exclude_tags, 'aarch64') && !contains(toJSON(fromJson(needs.config_workflow.outputs.data).workflow_config.filtered_jobs), '"Build (arm_binary)"')}}
>>>>>>> 267dbda065b6 (Merge pull request #3112 from Altinity/fix/antalya-26.11/no-draft-ci-skip)
    uses: ./.github/workflows/regression.yml
    secrets: inherit
    with:
      runner_type: altinity-regression-tester-aarch64
      commit: {REGRESSION_HASH}
      arch: aarch64
      build_sha: ${{ github.event_name == 'pull_request' && github.event.pull_request.head.sha || github.sha }}
      timeout_minutes: 210
      workflow_config: ${{ needs.config_workflow.outputs.data }}
""",
        "CIReport": r"""
  FinishCIReport:
    if: ${{ !cancelled() && needs.config_workflow.outputs.pipeline_status != '' }}
    needs:
{ALL_JOBS}
    runs-on: [self-hosted, altinity-on-demand, altinity-style-checker]
    steps:
      - name: Check out repository code
        uses: actions/checkout@v6
        with:
          clean: true
      - name: Finalize workflow report
        if: ${{ !cancelled() }}
        uses: ./.github/actions/create_workflow_report
        with:
          final: true
""",
    }
    ADDITIONAL_JOBS_BANNER = r"""
##########################################################################################
##################################### ALTINITY JOBS ######################################
##########################################################################################
"""
