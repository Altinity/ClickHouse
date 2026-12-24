from praktika import Workflow

from ci.defs.altinity_jobs import AltinityArtifactConfigs, AltinityJobConfigs

from ci.defs.defs import (
    DOCKERS,
    GH_AUTH_TRUSTED_LAMBDA_NAME,
    LOOM_SECRETS,
    SECRETS,
    ArtifactConfigs,
    with_long_retention_tags,
)
from ci.defs.job_configs import JobConfigs
from ci.jobs.scripts.workflow_hooks.filter_job import should_skip_job
from ci.workflows.pull_request import REGULAR_BUILD_NAMES, WINDOWS_BUILD_JOB

# On master the plain (non-sanitizer) stateless suite runs against the optimized release
# binary, the same `arm_release` `functional_tests_jobs` that pull requests run. Master does
# not run the LLVM coverage jobs (the scheduled coverage workflow does), so the
# `amd_llvm_coverage` jobs of `functional_tests_jobs` are dropped and the `DBReplicated`,
# `ParallelReplicas` and `AsyncInsert` configurations run on the `arm_release` build, exactly
# as in pull requests (see `ci/workflows/pull_request.py`). The full `amd_release` suite that
# used to run here moved to the merge queue (`functional_tests_full_mq_jobs`), where it gates
# the merge instead of only reporting a failure after it already reached master.
MASTER_FUNCTIONAL_TESTS_JOBS = (
    [
        job
        for job in JobConfigs.functional_tests_jobs
        if "llvm_coverage" not in job.name
    ]
    + JobConfigs.functional_tests_arm_release_coverage_replacement_pr_jobs
    + JobConfigs.functional_tests_arm_release_plan_based_parallel_replicas_jobs
    + JobConfigs.functional_tests_arm_release_clock_offset_jobs
)

# NOTE (strtgbb): the fork uploads and long-retains the stripped release binaries too;
# this list feeds both the retention tagging and the artifact declarations below.
clickhouse_binaries_with_tags = with_long_retention_tags(
    ArtifactConfigs.clickhouse_binaries
    + ArtifactConfigs.clickhouse_stripped_binaries
)

workflow = Workflow.Config(
    name="MasterCI",
    event=Workflow.Event.DISPATCH,
    tags=["*"],
    inputs=[
        Workflow.Config.InputConfig(
            name="no_cache",
            description="Run without cache",
            is_required=False,
            default_value="false",
            is_boolean=True,
        ),
    ],
    engine=Workflow.Engine.GH_ACTIONS,
    jobs=[
        # NOTE (strtgbb): we don't run tidy build jobs
        # *JobConfigs.tidy_build_arm_jobs,
        *JobConfigs.build_jobs,
        JobConfigs.coverage_build_jobs[1],
        # NOTE (strtgbb): no clickhouse-examples, nothing uses it and it delays the ThinLTO link of clickhouse
        *JobConfigs.release_build_jobs,
        # *JobConfigs.performance_reference_build_jobs,
        *[
            job.set_run_after(
                REGULAR_BUILD_NAMES
            )
            for job in JobConfigs.special_build_jobs
            if "ppc64le" in job.name
        ],
        # NOTE (strtgbb): the wasm parser is built on PRs only; master skips it
        # *JobConfigs.wasm_parser_build_jobs,
        JobConfigs.smoke_test_ppc64le,
        *JobConfigs.unittest_jobs,
        JobConfigs.docker_server,
        JobConfigs.docker_keeper,
        *JobConfigs.install_check_master_jobs,
        *AltinityJobConfigs.sign_release_jobs,
        *JobConfigs.compatibility_test_jobs,
        *[
            j
            for j in MASTER_FUNCTIONAL_TESTS_JOBS
            if "coverage" not in j.name
        ],
        # NOTE (strtgbb): per-test coverage runs on master; targeted PR selection
        # reads these rows, scoped to the branch (see SelectionConfig.branch).
        *JobConfigs.functional_tests_jobs_coverage,
        *JobConfigs.integration_test_per_test_coverage_jobs,
        *JobConfigs.functional_tests_jobs_azure,
        *JobConfigs.integration_test_jobs_required,
        *JobConfigs.integration_test_jobs_non_required,
        *JobConfigs.integration_test_arm_release_coverage_replacement_pr_jobs,
        *JobConfigs.stress_test_jobs,
        *JobConfigs.stress_test_azure_jobs,
        *JobConfigs.ast_fuzzer_jobs,
        *JobConfigs.lacasadeldolor_jobs,
        # *JobConfigs.performance_comparison_with_master_head_jobs, # NOTE (strtgbb): fails due to GH secrets not being handled properly
        # *JobConfigs.clickbench_jobs,
        JobConfigs.sqltest_master_job,
        JobConfigs.sqllogic_test_master_job,
        JobConfigs.sqlstorm_test_job,
        # JobConfigs.docs_examples_job,
    ],
    additional_jobs=[
        "GrypeScan",
        "Regression",
        "CIReport",
    ],
    artifacts=[
        *ArtifactConfigs.unittests_binaries,
        *clickhouse_binaries_with_tags,
        *ArtifactConfigs.clickhouse_binaries_gh,
        # Its producer is commented out above, so nothing uploads these
        # *ArtifactConfigs.clickhouse_performance_reference_binaries,
        *ArtifactConfigs.clickhouse_darwin_plain_binaries,
        *ArtifactConfigs.clickhouse_debians,
        *ArtifactConfigs.clickhouse_rpms,
        *ArtifactConfigs.clickhouse_tgzs,
        ArtifactConfigs.clickhouse_wasm,
        ArtifactConfigs.wasm_parser,
        *AltinityArtifactConfigs.signed_hashes,
        ArtifactConfigs.fuzzers,
        ArtifactConfigs.fuzzers_corpus,
        # ArtifactConfigs.clickhouse_examples,
    ],
    dockers=DOCKERS,
    enable_dockers_manifest_merge=True,
    set_latest_for_docker_merged_manifest=True,
    secrets=SECRETS + LOOM_SECRETS,
    enable_job_filtering_by_changes=False,
    enable_cache=True,
    enable_report=True,
    enable_cidb=True,
    enable_commit_status_on_failure=True,
    enable_slack_feed=False,
    pre_hooks=[
        '[ "$GITHUB_REF_TYPE" != "tag" ] || python3 ./ci/jobs/scripts/clickhouse_version.py --check-tag',
        # "python3 ./ci/jobs/scripts/workflow_hooks/store_data.py", # NOTE (carlosfelipeor): we don't use this in master CI
        "python3 ./ci/jobs/scripts/workflow_hooks/version_log.py",
        "python3 ./ci/jobs/scripts/workflow_hooks/parse_ci_tags.py",
        # "python3 ./ci/jobs/scripts/workflow_hooks/merge_sync_pr.py", # NOTE (strtgbb): we don't do this
        # "python3 ./ci/jobs/scripts/workflow_hooks/loom_code_refresh.py",
    ],
    workflow_filter_hooks=[should_skip_job],
    post_hooks=[],
    # merge_sync_pr.py needs a token with a broader permission scope - mint it
    # from the dedicated lambda.
    #gh_auth_lambda_name=GH_AUTH_TRUSTED_LAMBDA_NAME,
)

WORKFLOWS = [
    workflow,
]
