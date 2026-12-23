from praktika import Workflow


from ci.defs.defs import (
    BASE_BRANCH,
    DOCKERS,
    SECRETS,
    ArtifactConfigs,
    ArtifactNames,
    JobNames,
)
from ci.defs.job_configs import JobConfigs
from ci.jobs.scripts.workflow_hooks.filter_job import (
    PR_SINGLE_ARCH_SKIPPED_BUILDS,
    PR_SINGLE_ARCH_SKIPPED_JOBS,
    configure_performance_shards,
    configure_toolchain_builds,
    should_skip_job,
)
from ci.jobs.scripts.workflow_hooks.trusted import can_be_tested

# PR sanitizer jobs repeat tests related to the change to find intermittent failures.
# Debug and plain binary jobs run the full suite. Master keeps the full suite in
# every configuration; coverage-based targeting is specific to pull requests.
FUNCTIONAL_TESTS_JOBS = JobConfigs.functional_tests_pr_jobs

ALL_FUNCTIONAL_TESTS = [job.name for job in FUNCTIONAL_TESTS_JOBS]

CORE_BLOCKING_JOB_NAMES = [
    job.name
    for job in FUNCTIONAL_TESTS_JOBS
    if any(
        substr in job.name
        for substr in (
            "_debug, parallel",
            "_release, parallel",
            "_release, sequential",
            "_asan_ubsan, db disk, distributed plan, targeted",
        )
    )
] + [
    job.name
    for job in JobConfigs.unittest_jobs
]

# Starts right after its build, like the gate, but is not part of it: its coverage-based
# selection grows with the PR, and on the largest PRs it ran 100-160 minutes, which delayed
# stage 2 by up to an hour. It was the only failing gate job on 2.1% of PR commits, and stage 2
# has integration jobs of its own (the full `arm_release` run and the other targeted ones).
UNGATED_INTEGRATION_JOB_NAMES = [
    job.name
    for job in JobConfigs.integration_test_targeted_pr_jobs
    if "_asan_ubsan, db disk, targeted" in job.name
]

STYLE_AND_FAST_TESTS = [
    # JobNames.STYLE_CHECK,
    JobNames.FAST_TEST,
    # *[j.name for j in JobConfigs.tidy_build_arm_jobs],
]

CODE_REVIEW_BLOCKING_JOBS = [
    JobNames.STYLE_CHECK,
]

# The build jobs wait for the AI `Code Review` on top of the preliminary checks: while the PR
# has unresolved blocking review threads the review job turns red, and GitHub Actions then skips
# every job whose `needs` sees that failure. Gating the builds therefore drops the whole expensive
# matrix (every test consumes a build artifact, so it transitively needs the build and the review),
# so it does not run on code that is going to change again. A resolved review (or the
# `ignore-unresolved-threads` label) turns the job green and releases the matrix; see
# `ci/jobs/codex_review_job.py` and `.github/workflows/rerun_on_review_threads.yml`.
# NOTE: the fork does not run the AI `Code Review`, so the builds wait for the fast test only.
BUILD_GATE_JOBS = STYLE_AND_FAST_TESTS

REGULAR_BUILD_NAMES = [job.name for job in JobConfigs.build_jobs]

WINDOWS_BUILD_JOB = next(
    job for job in JobConfigs.special_build_jobs if "(amd_windows)" in job.name
)

SPECIAL_BUILD_JOBS_EXCEPT_WINDOWS = [
    job for job in JobConfigs.special_build_pr_jobs if job.name != WINDOWS_BUILD_JOB.name
]

PLAIN_FUNCTIONAL_TEST_JOB = [
    j for j in JobConfigs.functional_tests_jobs if "amd_debug, parallel" in j.name
][0]

# Pull requests run the integration tests only in targeted jobs (the changed tests, the
# tests covering the changed lines and the tests that failed in the PR before, each run
# once), except for the full `arm_release` run below and, with the `ci-coverage` or
# `ci-llvm-coverage` label, the full LLVM coverage run and the tests excluded from it.
INTEGRATION_TARGETED_JOBS = JobConfigs.integration_test_targeted_pr_jobs

# The LLVM coverage jobs run in pull requests only with the `ci-coverage` or `ci-llvm-coverage`
# label (see `should_skip_job`); by default these `arm_release` jobs run the same configurations instead.
# Master runs the coverage jobs on every commit.
FUNCTIONAL_COVERAGE_REPLACEMENT_JOBS = (
    JobConfigs.functional_tests_arm_release_coverage_replacement_pr_jobs
)
INTEGRATION_COVERAGE_REPLACEMENT_JOBS = (
    JobConfigs.integration_test_arm_release_coverage_replacement_pr_jobs
)

PLAIN_INTEGRATION_TEST_JOB = [
    j for j in INTEGRATION_TARGETED_JOBS if "(amd_tsan, targeted)" in j.name
][0]

workflow = Workflow.Config(
    name="PR",
    engine=Workflow.Engine.GH_ACTIONS,
    event=Workflow.Event.PULL_REQUEST,
    base_branches=[BASE_BRANCH, "releases/*", "antalya-*", "stable-*", "fips-*"],
    if_condition="github.repository == github.event.pull_request.head.repo.full_name || github.event_name == 'workflow_dispatch'",
    jobs=[
        # JobConfigs.style_check,
        # JobConfigs.code_review.set_run_after(CODE_REVIEW_BLOCKING_JOBS),
        # JobConfigs.docs_job_mintlify,
        JobConfigs.fast_test,
        # *JobConfigs.darwin_fast_test_jobs,
        # *JobConfigs.tidy_build_arm_jobs,
        *[
            job.set_run_after(BUILD_GATE_JOBS)
            # NOTE (strtgbb): plain builds, no clickhouse-examples (fork policy).
            for job in JobConfigs.build_jobs
        ],
        *[
            job.set_run_after(BUILD_GATE_JOBS)
            for job in JobConfigs.extra_validation_build_jobs
        ],
        # First wave, like the regular builds: nearly every test now runs on the release
        # binary, so it must start as early as possible rather than after the other builds.
        *[
            job.set_run_after(BUILD_GATE_JOBS)
            # NOTE (strtgbb): no clickhouse-examples, nothing uses it and it delays the ThinLTO link of clickhouse
            for job in JobConfigs.release_build_jobs
        ],
        # NOTE (strtgbb): upstream 26.11 moved ppc64le to the merge queue, which this branch
        # does not run; this branch builds and smoke-tests it on PRs (see `ppc64le` support).
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.special_build_jobs
            if "ppc64le" in job.name
        ],
        JobConfigs.smoke_test_ppc64le,
        # Gated like the regular builds rather than like the special ones: it is the only job
        # that compiles the standalone parser at all, and it needs no build artifact, so there
        # is nothing to gain by deferring it behind the functional tests.
        *[
            job.set_run_after(BUILD_GATE_JOBS)
            for job in JobConfigs.wasm_parser_build_jobs
        ],
        # *[
        #     job.set_run_after(STYLE_AND_FAST_TESTS)
        #     for job in JobConfigs.build_llvm_coverage_job
        # ],
        # TODO: stabilize new jobs and remove set_allow_failure
        *[j.set_allow_failure() for j in JobConfigs.stateless_tests_targeted_pr_jobs],
        *[
            job.set_run_after(
                CORE_BLOCKING_JOB_NAMES
                if job.name not in UNGATED_INTEGRATION_JOB_NAMES
                else []
            )
            for job in INTEGRATION_TARGETED_JOBS
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.integration_test_contrib_tsan_pr_jobs
        ],
        # Fuzzer failures are a valid signal and block the merge, like those of the
        # untargeted `AST fuzzer` jobs. A failure matching an open issue still does
        # not block, through `enable_open_issues_check`.
        *JobConfigs.ast_fuzzer_targeted_pr_jobs,
        # *JobConfigs.stateless_tests_flaky_pr_jobs,
        # The non-sanitizer (`amd_release`) flaky check, so a test that is only
        # too slow (or only flaky) without a sanitizer is reported in the PR.
        # *JobConfigs.stateless_tests_flaky_amd_release_jobs,
        # *JobConfigs.integration_test_asan_flaky_pr_jobs,
        # Per-arch Bugfix Validation Checks (functional + integration tests on
        # both amd64 and aarch64). Each per-arch variant has
        # `allow_failure=True` so an individual FAIL doesn't block PR merge -
        # the aggregate decision (validate iff at least one arch passed) lives
        # in the `new_tests_check.py` workflow post-hook below.
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.bugfix_validation_ft_pr_jobs
        # ],
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.bugfix_validation_it_jobs
        # ],
        # Unit-test (gtest) bugfix validation: a single ARM-only job (allow_failure)
        # that builds a merge-base "before" binary and runs the touched suite against it.
        # It is not part of the per-arch FT/IT aggregation; instead new_tests_check.py
        # blocks the unit case iff this job reported a definitive FAIL (failed to
        # reproduce) — a reproduction or an inconclusive ERROR does not block.
        # Like the sibling FT/IT jobs, it is deferred behind the core blocking jobs.
        JobConfigs.bugfix_validation_ut_job.set_run_after(CORE_BLOCKING_JOB_NAMES),
        *[
            j.set_run_after(
                CORE_BLOCKING_JOB_NAMES if j.name not in CORE_BLOCKING_JOB_NAMES else []
            )
            for j in FUNCTIONAL_TESTS_JOBS
            if "coverage" not in j.name
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.functional_tests_azure_targeted_pr_jobs
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in FUNCTIONAL_COVERAGE_REPLACEMENT_JOBS
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in INTEGRATION_COVERAGE_REPLACEMENT_JOBS
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.functional_tests_arm_release_plan_based_parallel_replicas_jobs
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.functional_tests_arm_release_clock_offset_jobs
        ],
        # NOTE (strtgbb): the LLVM coverage family is too expensive on this branch's
        # fleet; the `arm_release` coverage replacement jobs above are the default.
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.functional_test_llvm_coverage_jobs
        # ],
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.functional_test_excluded_from_llvm_job
        # ],
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.integration_test_llvm_coverage_jobs
        # ],
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.integration_test_excluded_from_llvm_job
        # ],
        *JobConfigs.unittest_jobs,
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.unittest_llvm_coverage_job
        # ],
        JobConfigs.docker_server,
        JobConfigs.docker_keeper,
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.install_check_jobs
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.compatibility_test_jobs
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.stress_test_jobs
        ],
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.upgrade_test_jobs
        # ], # TODO: customize for our repo
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.ast_fuzzer_jobs
        ],
        *[
            job.set_run_after(CORE_BLOCKING_JOB_NAMES)
            for job in JobConfigs.lacasadeldolor_jobs
        ],
        # NOTE (strtgbb): failed previously due to GH secrets not being handled properly, try again later
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.performance_comparison_pr_jobs
        # ],
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.performance_comparison_iceberg_jobs
        # ],
        # NOTE (strtgbb): both need the clickhouse-examples artifact, which this branch
        # does not build or upload (see the commented examples lines above and below).
        # JobConfigs.parser_memory_check_job,
        # JobConfigs.storage_memory_check_job,
        # NOTE (strtgbb): this branch does not run ClickBench, LLVM coverage, PromQL
        # compliance, or build-profile diff on PRs (Inc-only or too expensive).
        # *[
        #     job.set_run_after(CORE_BLOCKING_JOB_NAMES)
        #     for job in JobConfigs.clickbench_jobs
        # ],
        # JobConfigs.llvm_coverage_job,
        # JobConfigs.promql_compliance_job.set_run_after(
        #     INTEGRATION_TARGETED_JOBS
        #     + INTEGRATION_COVERAGE_REPLACEMENT_JOBS
        #     + JobConfigs.integration_test_llvm_coverage_jobs
        #     + JobConfigs.integration_test_excluded_from_llvm_job,
        #     reset=True,
        # ),
        # JobConfigs.build_profile_diff_job.set_allow_failure(),
        # NOTE (strtgbb): builds and runs the examples, which this branch does not produce.
        # JobConfigs.docs_examples_job.set_run_after(CORE_BLOCKING_JOB_NAMES),
        # Keeper stress (PR): 3 no-fault scenarios (prod-mix, read-multi, write-multi),
        # default backend only, 15 min each. Runs when `KEEPER_STRESS_PATHS` (filter_job.py) change.
        JobConfigs.keeper_stress_job.set_name("Keeper Stress Tests (PR)").set_timeout(
            3 * 3600
        ),
        # NOTE: the fork does not run the AI `Code Review`, so the opt-in toolchain builds are not gated on it.
        *JobConfigs.toolchain_build_jobs,
    ],
    additional_jobs=["GrypeScan", "RegressionPR", "CIReport"],
    artifacts=[
        *ArtifactConfigs.unittests_binaries,
        *ArtifactConfigs.clickhouse_binaries,
        *ArtifactConfigs.clickhouse_binaries_gh,
        *ArtifactConfigs.clickhouse_stripped_binaries,
        *ArtifactConfigs.clickhouse_darwin_plain_binaries,
        *ArtifactConfigs.clickhouse_debians,
        *ArtifactConfigs.clickhouse_rpms,
        *ArtifactConfigs.clickhouse_tgzs,
        ArtifactConfigs.clickhouse_wasm,
        ArtifactConfigs.wasm_parser,
        ArtifactConfigs.fuzzers,
        ArtifactConfigs.fuzzers_corpus,
        # ArtifactConfigs.clickhouse_examples,
        # *ArtifactConfigs.llvm_profdata_file,
        # ArtifactConfigs.llvm_coverage_info_file,
        ArtifactConfigs.toolchain_pgo_bolt_amd,
        ArtifactConfigs.toolchain_pgo_bolt_arm,
    ],
    dockers=DOCKERS,
    enable_dockers_manifest_merge=True,
    secrets=SECRETS,
    enable_job_filtering_by_changes=True,
    enable_cache=True,
    enable_report=True,
    enable_cidb=True,
    enable_merge_ready_status=False,  # NOTE (strtgbb): we don't use this, TODO, see if we can use it
    enable_gh_summary_comment=False,
    enable_commit_status_on_failure=True,
    enable_open_issues_check=False,
    enable_slack_feed=False,
    # The Config Workflow stores the PR diff once for the jobs that select tests by it.
    ext={"enable_change_diff": True},
    pre_hooks=[
        # can_be_tested, # NOTE (strtgbb): relies on labels we don't use
        # "python3 ./ci/jobs/scripts/workflow_hooks/ci_links.py", # TODO: See if useful
        "python3 ./ci/jobs/scripts/workflow_hooks/store_data.py",
        # "python3 ./ci/jobs/scripts/workflow_hooks/pr_labels_and_category.py", # NOTE (strtgbb): relies on labels we don't use
        # "python3 ./ci/jobs/scripts/workflow_hooks/review_state.py", # NOTE: the fork does not run the AI code review
        # configure_performance_shards,
        # configure_toolchain_builds,
        "python3 ./ci/jobs/scripts/workflow_hooks/version_log.py",
        "python3 ./ci/jobs/scripts/workflow_hooks/parse_ci_tags.py",
        # "python3 ./ci/jobs/scripts/workflow_hooks/team_notifications.py",
    ],
    workflow_filter_hooks=[should_skip_job],
    post_hooks=[
        # "python3 ./ci/jobs/scripts/workflow_hooks/pr_body_check.py", # NOTE (strtgbb): Maybe we can use this
        # "python3 ./ci/jobs/scripts/workflow_hooks/feature_docs.py", # NOTE (strtgbb): we don't build docs
        # "python3 ./ci/jobs/scripts/workflow_hooks/new_tests_check.py", # NOTE (strtgbb): we don't use this
        # "python3 ./ci/jobs/scripts/workflow_hooks/can_be_merged.py", # NOTE (strtgbb): relies on labels we don't use
        # "python3 ./ci/jobs/scripts/workflow_hooks/check_report_messages.py", # TODO: What does this do?
    ],
    job_aliases={
        # plain integration test job, no dist plan; runs `--test` as a regular job locally
        "integration": PLAIN_INTEGRATION_TEST_JOB.name,
        "fast": "Fast test",
        "functional": PLAIN_FUNCTIONAL_TEST_JOB.name,
        "build_debug": "Build (amd_debug)",
        "build": "Build (amd_release)",
    },
    # runs_on_label_prefix="pr-", # NOTE (strtgbb): What does this do?
    #ai_orchestrator=Workflow.OrchestratorAI.Config(
    #    enabled=False,
    #    provider="bedrock",
    #    model="global.anthropic.claude-sonnet-5",
    # ), # NOTE (strtgbb): What does this do?
)

# `should_skip_job` skips these builds together with the stress tests that use them, so
# no other job may require their binaries: it would find no artifact to download.
_SINGLE_ARCH_SKIPPED_ARTIFACTS = {
    artifact
    for job in workflow.jobs
    if job.name in PR_SINGLE_ARCH_SKIPPED_BUILDS
    for artifact in job.provides
}
assert len(UNGATED_INTEGRATION_JOB_NAMES) == 1, (
    "the ASan targeted integration job is not found by its name"
)
# NOTE (strtgbb): compare build names, not artifact counts: this branch's builds each
# provide a plain and a _GH artifact, so one build no longer means one artifact.
assert {
    job.name
    for job in workflow.jobs
    if job.name in PR_SINGLE_ARCH_SKIPPED_BUILDS
} == set(PR_SINGLE_ARCH_SKIPPED_BUILDS), (
    "every build in PR_SINGLE_ARCH_SKIPPED_BUILDS must be in the PR workflow"
)
_SINGLE_ARCH_SKIPPED_ARTIFACT_USERS = [
    job.name
    for job in workflow.jobs
    if job.name not in PR_SINGLE_ARCH_SKIPPED_JOBS
    and _SINGLE_ARCH_SKIPPED_ARTIFACTS & set(job.requires or [])
]
assert not _SINGLE_ARCH_SKIPPED_ARTIFACT_USERS, (
    f"jobs {_SINGLE_ARCH_SKIPPED_ARTIFACT_USERS} require binaries of "
    f"{PR_SINGLE_ARCH_SKIPPED_BUILDS}, which pull requests skip: remove the build "
    "from PR_SINGLE_ARCH_SKIPPED_BUILDS in ci/jobs/scripts/workflow_hooks/filter_job.py"
)

WORKFLOWS = [
    workflow,
]
