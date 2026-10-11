#!/bin/bash
set -e

echo "$(date '+%H:%M:%S') =========================================="
echo "$(date '+%H:%M:%S') 1. Starting Spanner Omni locally..."
echo "$(date '+%H:%M:%S') =========================================="
docker rm -f spanner-omni-local 2>/dev/null || true
docker run -d --name spanner-omni-local -p 30000:15000 us-docker.pkg.dev/spanner-omni/images/spanner-omni:2026.r1-beta.2 start-single-server
echo "$(date '+%H:%M:%S') Waiting for Spanner Omni to fully boot (15 seconds)..."
sleep 15

echo ""
echo "$(date '+%H:%M:%S') =========================================="
echo "$(date '+%H:%M:%S') 2. Initializing Database and Populating Data..."
echo "$(date '+%H:%M:%S') =========================================="
# Run a quick python script inside python:3.10-slim to populate without breaking host env
docker run --rm -v "$(pwd)":/app -w /app \
    -e PYTHONWARNINGS=ignore -e PIP_DISABLE_PIP_VERSION_CHECK=1 -e PIP_ROOT_USER_ACTION=ignore \
    python:3.10-slim bash -c "pip install -q google-cloud-spanner >/dev/null 2>&1 && python spanner/tracing/local_init.py"

echo ""
echo "$(date '+%H:%M:%S') =========================================="
echo "$(date '+%H:%M:%S') 3. Running YCSB Benchmark..."
echo "$(date '+%H:%M:%S') =========================================="
# Run Python workload script inside the isolated 3.10 container
docker run --rm -v "$(pwd)":/app -w /app \
    -e PYTHONWARNINGS=ignore -e PIP_DISABLE_PIP_VERSION_CHECK=1 -e PIP_ROOT_USER_ACTION=ignore \
    python:3.10-slim bash -c "pip install -q google-cloud-spanner >/dev/null 2>&1 && python spanner/tracing/local_workload.py"

echo ""
echo "$(date '+%H:%M:%S') =========================================="
echo "$(date '+%H:%M:%S') 4. Extracting Stats using Docker Wrapper!"
echo "$(date '+%H:%M:%S') =========================================="
echo "$(date '+%H:%M:%S') Waiting 65 seconds for Spanner Omni to flush query stats to SPANNER_SYS..."
sleep 65
./spanner/tracing/run_stats.sh host.docker.internal

echo ""
echo ""
echo "$(date '+%H:%M:%S') =========================================="
echo "$(date '+%H:%M:%S') Cleaning up local Omni container..."
echo "$(date '+%H:%M:%S') =========================================="
docker rm -f spanner-omni-local >/dev/null 2>&1
echo "$(date '+%H:%M:%S') All done!"
