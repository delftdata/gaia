#!/bin/bash

# Change directory to the crdb folder
cd "$(dirname "$0")"

echo "Stopping and removing tracing containers..."
docker compose -f docker-compose-tracing.yml down -v
