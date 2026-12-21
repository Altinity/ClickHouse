import os

S3_BUCKET_NAME = os.environ.get("S3_ARTIFACT_BUCKET") or ""
S3_REPORT_BUCKET_NAME = S3_BUCKET_NAME
S3_BUCKET_HTTP_ENDPOINT = f"{S3_BUCKET_NAME}.s3.amazonaws.com"
S3_REPORT_BUCKET_HTTP_ENDPOINT = S3_BUCKET_HTTP_ENDPOINT

S3_BUCKET_TO_HTTP_ENDPOINT = {
    S3_BUCKET_NAME: S3_BUCKET_HTTP_ENDPOINT,
    S3_REPORT_BUCKET_NAME: S3_REPORT_BUCKET_HTTP_ENDPOINT,
}

# NOTE (strtgbb): upstream targets a named SSO profile in ~/.aws/config; CI
# authenticates with the exported access keys, so use the default chain.
AWS_PROFILE = ""


class RunnerLabels:
    STYLE_CHECK_AMD = ["self-hosted", "altinity-on-demand", "altinity-style-checker"]
    STYLE_CHECK_ARM = [
        "self-hosted",
        "altinity-on-demand",
        "altinity-style-checker-aarch64",
    ]


MAIN_BRANCH = "antalya"
# Mirror upstream's derivation (`ci/settings/settings.py`: the engine whitelist
# reads S3_ARTIFACT_BUCKET, derived from S3_BUCKET_NAME): the whitelist copies
# field by field from this file, so the alias must be redeclared here too, or
# containers keep upstream's bucket literal.
S3_ARTIFACT_BUCKET = S3_BUCKET_NAME
CI_CONFIG_RUNS_ON = RunnerLabels.STYLE_CHECK_AMD

ENABLE_MULTIPLATFORM_DOCKER_IN_ONE_JOB = False
DOCKER_BUILD_AND_MERGE_RUNS_ON = RunnerLabels.STYLE_CHECK_AMD
DOCKER_BUILD_ARM_RUNS_ON = RunnerLabels.STYLE_CHECK_ARM

CACHE_S3_PATH = f"{S3_BUCKET_NAME}/ci_ch_cache" if S3_BUCKET_NAME else ""
HTML_S3_PATH = S3_REPORT_BUCKET_NAME
S3_REPORT_BUCKET = S3_REPORT_BUCKET_NAME
S3_EXTERNAL_BUCKETS = {
    S3_BUCKET_NAME: {"http_endpoint": S3_BUCKET_HTTP_ENDPOINT},
    S3_REPORT_BUCKET_NAME: {"http_endpoint": S3_REPORT_BUCKET_HTTP_ENDPOINT},
}
ENABLE_ARTIFACTS_REPORT = True

COMPRESS_THRESHOLD_MB = 32
TEXT_CONTENT_EXTENSIONS = [".txt", ".log", ".err", ".out", ".tsv", ".csv", ".json"]

DOCKERHUB_USERNAME = "altinityinfra"
# NOTE (strtgbb): upstream's SECRET_DOCKER_REGISTRY holds a JSON blob; the fork
# keeps the registry password in the plaintext DOCKER_PASSWORD secret and
# Secret.Config.get_value composes the JSON from it for that role.
DOCKERHUB_SECRET = "DOCKER_PASSWORD"

CI_DB_DB_NAME = "gh-data"
CI_DB_TABLE_NAME = "checks"
SECRET_CI_DB_URL = "CLICKHOUSE_TEST_STAT_URL"
SECRET_CI_DB_USER = "CLICKHOUSE_TEST_STAT_LOGIN"
SECRET_CI_DB_PASSWORD = "CLICKHOUSE_TEST_STAT_PASSWORD"

# to post links for reading statistics in html report (with read-only user)
CI_DB_READ_USER: str = ""
CI_DB_READ_URL: str = os.environ.get("CLICKHOUSE_TEST_STAT_URL", "") + "play"

# ClickHouse Inc mints GH tokens via AWS Lambda. Altinity jobs use the
# ambient workflow token instead; a failed lambda auth used to skip
# post_commit_status entirely and empty the report job table.
GH_AUTH_LAMBDA_NAME: str = ""
GH_AUTH_LAMBDA_REGION: str = ""
USE_CUSTOM_GH_AUTH = False
# SECRET_GH_APP_ID: str = "woolenwolf_gh_app.clickhouse-app-id"
# SECRET_GH_APP_PEM_KEY: str = "woolenwolf_gh_app.clickhouse-app-key"

INSTALL_PYTHON_REQS_FOR_NATIVE_JOBS = ""

# NOTE (strtgbb): anonymous submodule fetches of non-tip pins get refused
# after the burst of ~150 clones; send the ambient gh token instead.
ENABLE_SUBMODULE_CLONE_AUTH = True

# Most runners are in Hetzner (hel1): cache there to avoid AWS egress.
CI_CACHE_BUCKET = os.environ.get("HETZNER_CACHE_BUCKET") or ""
SUBMODULE_CACHE_S3_PATH = f"{CI_CACHE_BUCKET}/ci_ch_cache" if CI_CACHE_BUCKET else ""
if CI_CACHE_BUCKET:
    # S3.copy_file_to_s3 returns a public link to every upload
    S3_EXTERNAL_BUCKETS[CI_CACHE_BUCKET] = {
        "endpoint_url": "https://hel1.your-objectstorage.com",
        "http_endpoint": f"{CI_CACHE_BUCKET}.hel1.your-objectstorage.com",
        "region": "hel1",
        "access_key_env": "HETZNER_S3_ACCESS_KEY",
        "secret_key_env": "HETZNER_S3_SECRET_KEY",
        "public_read": True,
        # netcup runners get ~2.5 MB/s per connection from hel1
        "download_concurrency": 32,
    }

DISABLED_WORKFLOWS = [
    "backport_branches.py",
    "custom_build_praktika.py",
    "release_branches.py",
    "merge_queue.py",
    "hourly.py",
    "optimize_toolchain.py",
    "nightly_coverage.py",
    "nightly_fuzzers.py",
    "nightly_jepsen.py",
    "nightly_statistics.py",
    "nightly_keeper.py",
    "nightly_keeper_faults.py",
    "nightly_upload.py",
    "optimize_clickhouse.py",
    "pr_version_info.py",
    "VectorSearchStress.py",
    "auto_releases.py",
    "create_release.py",
    "create_release_branch.py",
    "nightly_docs_autogen.py",
    "weekly_cfi.py",
    "sync_silk.py",
    "nightly_changelog.py",
    "nightly_cloud_api_docs.py",
    "nightly_reproducible_build.py",
]

DEFAULT_LOCAL_TEST_WORKFLOW = "pull_request.py"
READY_FOR_MERGE_CUSTOM_STATUS_NAME = "Mergeable Check"
