#!/bin/bash

# Change directory to the crdb folder
cd "$(dirname "$0")"

echo "Stopping any existing tracing containers..."
./stop_tracing_local.sh

echo "Starting Jaeger and CockroachDB..."
docker compose -f docker-compose-tracing.yml up -d

echo "Waiting for CockroachDB to be ready..."
sleep 5

echo "Configuring CockroachDB to stream traces to Jaeger..."
# The Jaeger container is reachable by the crdb-node container at 'jaeger:4317'
docker exec -it crdb-tracing-node cockroach sql --insecure -e "SET CLUSTER SETTING trace.opentelemetry.collector = 'jaeger:4317';"
docker exec -it crdb-tracing-node cockroach sql --insecure -e "SET CLUSTER SETTING sql.trace.txn.enable_threshold = '0s';"

echo ""
echo "=========================================================="
echo "Tracing environment is ready!"
echo "Jaeger UI is available at: http://localhost:16686"
echo "CockroachDB is running on localhost:26257"
echo ""
echo "Run your benchmark script against localhost:26257."
echo "Every transaction will be streamed to Jaeger automatically."
echo "=========================================================="
