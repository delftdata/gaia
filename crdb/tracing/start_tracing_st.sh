#!/bin/bash

# Defaults
USER="omraz"
PRIMARY_IP="131.180.125.57"
SSH_NODE="st5"
DURATION="30s"

while getopts "u:i:n:d:h" opt; do
  case $opt in
    u) USER="$OPTARG" ;;
    i) PRIMARY_IP="$OPTARG" ;;
    n) SSH_NODE="$OPTARG" ;;
    d) DURATION="$OPTARG" ;;
    h) echo "Usage: $0 [-u user] [-i ip] [-n ssh_node] [-d duration]"
       echo "  -u: SSH User (default: omraz)"
       echo "  -i: Target Internal IP to host Jaeger (default: 131.180.125.57)"
       echo "  -n: SSH Hostname/Alias (default: st5)"
       echo "  -d: TPC-C benchmark burst duration (default: 30s)"
       exit 0 ;;
    \?) echo "Invalid option -$OPTARG" >&2; exit 1 ;;
  esac
done

echo "Connecting to $USER@$SSH_NODE to start Jaeger (internal IP: $PRIMARY_IP)..."
# Use --net=host so it can receive OTLP traces directly on the node's IP
ssh -o StrictHostKeyChecking=no "$USER@$SSH_NODE" "docker rm -f crdb-jaeger 2>/dev/null || true; docker run -d --name crdb-jaeger --net=host -e COLLECTOR_OTLP_ENABLED=true jaegertracing/all-in-one:latest"

echo "Waiting for Jaeger to start..."
sleep 5

echo "Configuring CockroachDB to stream traces to Jaeger at $PRIMARY_IP..."
SQL="
SET CLUSTER SETTING trace.opentelemetry.collector = '$PRIMARY_IP:4317';
SET CLUSTER SETTING sql.trace.txn.enable_threshold = '0s';
"
ssh -o StrictHostKeyChecking=no "$USER@$SSH_NODE" "docker exec -i crdb-node ./cockroach sql --insecure --host=localhost <<EOF
$SQL
EOF"

echo "Running TPC-C benchmark for $DURATION to generate traces..."
ssh -o StrictHostKeyChecking=no "$USER@$SSH_NODE" "docker exec -i crdb-node ./cockroach workload run tpcc --db=geo_bench --duration=$DURATION \"postgresql://root@localhost:26257/geo_bench?sslmode=disable\""

echo ""
echo "=========================================================="
echo "Tracing burst complete!"
echo "To view traces, set up an SSH tunnel on your local machine:"
echo "  ssh -N -L 16686:localhost:16686 $SSH_NODE"
echo "Then open Jaeger UI at: http://localhost:16686"
echo "=========================================================="
