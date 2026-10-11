#!/bin/bash
# Wrapper script to run the Spanner tracing script in an isolated Python 3.10 environment via Docker.
# This avoids any Python 3.8 dependency issues on the host machine.

HOST_IP=${1:-"host.docker.internal"}

echo "Running Spanner tracing in isolated Python 3.10 container targeting $HOST_IP..."

docker run --rm \
    -v "$(pwd)":/app \
    -w /app \
    -e PYTHONWARNINGS=ignore -e PIP_DISABLE_PIP_VERSION_CHECK=1 -e PIP_ROOT_USER_ACTION=ignore \
    python:3.10-slim \
    bash -c "pip install -q google-cloud-spanner >/dev/null 2>&1 && python spanner/tracing/aggregate_spanner_stats.py --host $HOST_IP:30000"
