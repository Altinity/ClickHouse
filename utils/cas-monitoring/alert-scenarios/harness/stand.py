"""One Compose project with a separate network and volumes per concurrent scenario."""

import json
import os
import subprocess
from copy import deepcopy

COMPOSE = ["docker", "compose", "-p", "casalert"]
MAX_JOBS = 10


def template():
    files = ["-f", "docker-compose.yml"]
    binary = os.getenv("CASALERT_BIN")
    if binary:
        if not os.path.isfile(binary) or not os.access(binary, os.X_OK):
            raise ValueError("CASALERT_BIN must be an executable file")
        os.environ["CASALERT_BIN"] = os.path.abspath(binary)
        files += ["-f", "docker-compose.bin.yml"]
    return json.loads(subprocess.check_output([*COMPOSE, *files, "config", "--format", "json"], timeout=30))


def project(model, slots):
    """Expand the normalized Compose config, preserving local service DNS names."""
    config = {"services": {}, "networks": {}, "volumes": {}}
    for slot in slots:
        prefix = f"w{slot}-" if slot else ""
        network = prefix + "default"
        config["networks"][network] = {}
        for volume in model["volumes"]:
            config["volumes"][prefix + volume] = {}
        for name, service in deepcopy(model["services"]).items():
            service["container_name"] = "casalert-" + prefix + name
            service["networks"] = {network: {"aliases": [name]}}
            if "depends_on" in service:
                service["depends_on"] = {prefix + k: v for k, v in service["depends_on"].items()}
            for mount in service.get("volumes", []):
                if mount["type"] == "volume":
                    mount["source"] = prefix + mount["source"]
            for port in service.get("ports", []):
                port["published"] = str(int(port["published"]) + 5 * slot)
            config["services"][prefix + name] = service
    return config


def compose(config, *args, timeout=120):
    result = subprocess.run(
        [*COMPOSE, "-f", "-", *args], input=json.dumps(config), text=True, capture_output=True, timeout=timeout
    )
    if result.returncode:
        raise RuntimeError(f"compose {args[0]}: {result.stderr[-1000:]}")


def down(config):
    # A worker may have timed out with a follower still paused.
    paused = subprocess.check_output(
        [
            "docker",
            "ps",
            "--filter",
            "label=com.docker.compose.project=casalert",
            "--filter",
            "status=paused",
            "--format",
            "{{.Names}}",
        ],
        text=True,
        timeout=15,
    ).splitlines()
    for service in config["services"].values():
        if service["container_name"] in paused:
            subprocess.run(["docker", "unpause", service["container_name"]], check=True, timeout=15)
    compose(config, "down", "-v", "-t", "2", *config["services"])


def up(config):
    compose(config, "up", "-d", "--wait", "--wait-timeout", "180", timeout=210)
