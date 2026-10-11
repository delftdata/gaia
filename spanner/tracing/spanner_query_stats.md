# Spanner Query Statistics Analysis

This directory contains the tooling required to analyze the performance and distributed overhead of queries running on Google Spanner (and the Spanner Omni emulator). 

Unlike CockroachDB, which natively exports hierarchical internal execution traces (like `dist sender send`) to an OpenTracing backend (Jaeger), Spanner is a proprietary closed-source engine. Instead of raw traces, Spanner provides highly aggregated runtime statistics through its internal `SPANNER_SYS` tables.

## Quickstart

Because Spanner Omni strictly requires **Multiplexed Sessions**, the Python tracing script requires a newer Google Cloud Spanner SDK (which requires Python 3.9+). 

To avoid polluting your host machine's Python 3.8 environment, we provide a Docker wrapper script that runs the stats extraction in a disposable Python 3.10 container.

### Step 1: Run Your Workload
Run your workload on your host machine exactly as you normally would:
```bash
python3 tools/run_config_on_remote.py -w ycsb -c aws/conf_files/ycsb/aws_ycsb_spanner.conf -u ubuntu -db spanner -s scalability -i omraz/seq_eval:spanner_benchmark
```

### Step 2: Extract the Stats
Immediately after the workload finishes, run the Docker wrapper script and point it to your Spanner Primary node's IP:
```bash
./spanner/tracing/run_stats.sh <spanner-ip>
```

### What Does the Script Do?
1. Spins up a temporary `python:3.10-slim` Docker container.
2. Connects to the Spanner instance's `SPANNER_SYS.QUERY_STATS_TOP_MINUTE` table.
3. Retrieves the top queries executed in the last minute.
4. Breaks down the **Average Latency** into:
   - **CPU Time:** The time the Spanner node spent actively burning CPU to parse, optimize, or scan the data.
   - **Wait/Coordination Time:** The remainder of the latency. This accounts for Spanner's distributed overhead, including 2PC (Two-Phase Commit) network round trips, Paxos replication, locking, and (in production Spanner) the strict TrueTime commit wait.
5. Saves a CSV summary into `spanner/tracing/spanner_tracing_data_aggregates/`.

## Interpreting the Output

When you run the script, it will provide an output table like this:

```text
Query Prefix                                       | Count    | Avg Latency (ms)   | CPU Time (ms)   | Wait/Coordination Time (ms)
-----------------------------------------------------------------------------------------------------------------------------
UPDATE usertable SET field0 = @p1 WHERE ycsb_...   | 15420    |            14.20   |          3.10   |                     11.10
SELECT * FROM usertable WHERE ycsb_key = @p1...    | 8312     |             5.80   |          1.20   |                      4.60
-----------------------------------------------------------------------------------------------------------------------------
```

### CPU Time vs Wait Time
* **CPU Time (Useful Work + Parsing):** Represents the actual computation on the Spanner tablet server. This includes parsing the SQL string, optimizing the query plan, and physically scanning the disk blocks (similar to `colbatchscan` in CockroachDB).
* **Wait Time (Distributed Overhead):** Represents network and coordination delays. In Spanner, a large wait time usually correlates to:
  1. Network hops between nodes for routing.
  2. The Paxos synchronous replication delay (waiting for a quorum of nodes to acknowledge a write).
  3. The TrueTime commit wait (ensuring strict serializability by waiting out the clock uncertainty bound).

At the bottom of the output, the script provides an **Overall Split** percentage (e.g., *22.5% CPU Execution vs 77.5% Wait/Coordination Overhead*), giving you an immediate, high-level understanding of how heavily distributed overhead impacts your workload on Spanner compared to your academic prototypes.
