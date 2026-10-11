#!/bin/bash

# Defaults
USER="omraz"
PRIMARY_IP="131.180.125.57"
SSH_NODE="st5"

while getopts "u:i:n:h" opt; do
  case $opt in
    u) USER="$OPTARG" ;;
    i) PRIMARY_IP="$OPTARG" ;;
    n) SSH_NODE="$OPTARG" ;;
    h) echo "Usage: $0 [-u user] [-i ip] [-n ssh_node]"
       exit 0 ;;
    \?) echo "Invalid option -$OPTARG" >&2; exit 1 ;;
  esac
done

echo "Connecting to $USER@$SSH_NODE to stop Jaeger..."
ssh -o StrictHostKeyChecking=no "$USER@$SSH_NODE" "docker rm -f crdb-jaeger 2>/dev/null || true"

echo "Disabling CockroachDB tracing..."
SQL="
RESET CLUSTER SETTING trace.opentelemetry.collector;
RESET CLUSTER SETTING sql.trace.txn.enable_threshold;
"
ssh -o StrictHostKeyChecking=no "$USER@$SSH_NODE" "docker exec -i crdb-node ./cockroach sql --insecure --host=localhost <<EOF
$SQL
EOF"

echo "Done."
