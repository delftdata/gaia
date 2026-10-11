# CockroachDB Jaeger Tracing Setup

This setup allows you to locally stream CockroachDB transaction traces to a Jaeger `all-in-one` container for performance debugging.

## What's Included
1. **[docker-compose-tracing.yml](docker-compose-tracing.yml)**
   Deploys an all-in-one Jaeger container side-by-side with CockroachDB `v23.1.0`.

2. **[start_tracing_local.sh](start_tracing_local.sh)**
   A complete setup wrapper. It runs `docker compose`, brings up both instances, and then issues `SET CLUSTER SETTING` SQL statements to point CockroachDB's tracing engine securely to Jaeger via OpenTelemetry (OTLP).

3. **[stop_tracing_local.sh](stop_tracing_local.sh)**
   A cleanup script to nuke the docker-compose containers completely.

> [!NOTE]
> Client logic tracing (e.g. tracking when the benchmark script starts or waits over the network) is not included because it requires instrumenting the benchmark script with OpenTelemetry/OpenTracing itself. The setup strictly streams CockroachDB's internal traces to identify where it spends time internally on a query (e.g., query planning, consensus, writing to disk).

## Instructions

> [!IMPORTANT]  
> **Run all scripts from your local machine (this PC)!** The scripts automatically use SSH to connect to the remote nodes. Do not run them from inside the cluster.

### Tracing on a single local machine (YCSB)

1. Simply run the startup script on your local machine:
```bash
./crdb/tracing/start_tracing_local.sh
```

2. Run CockroachDB's built-in workload generator to instantly fire YCSB traffic at the cluster:
```bash
docker exec -it crdb-tracing-node cockroach workload init ycsb "postgresql://root@localhost:26257?sslmode=disable"
docker exec -it crdb-tracing-node cockroach workload run ycsb --duration=30s "postgresql://root@localhost:26257?sslmode=disable"
```

3. Open **http://localhost:16686** in your browser. 
Select `CockroachDB` as the Service, click **Find Traces**, and you'll see every individual transaction traced with span details!

When checking the details of a particular trace, you should see a timeline like this:

![jaeger trace](Cockroach_transaction_trace.png)

Using the 'Trace Flamegraph' you can get a breakdown like this:

![trace flamegraph](CRDB_trace_flamegraph.png)

4. Make sure to tear it down with `./crdb/tracing/stop_tracing_local.sh` when you are done to avoid conflicts with your other scripts!

### Tracing on the ST Cluster (TPC-C)

If you want to run traces on your distributed ST cluster to see cross-region latency overheads in real time, you can deploy Jaeger to one of the nodes and stream traces from the entire cluster.

1. Spin up and populate a CRDB cluster in the ST environment (run this step inside the ST node)
```bash
python3 crdb/manage_crdb.py --action start --config crdb/tu_cluster_crdb.json --license crdb/crdb_license.json -w tpcc -p <YOUR_PASSWORD>
```

2. Start tracing on the primary ST node (e.g. `131.180.125.57`). This script automatically runs a 30s TPC-C burst workload.
```bash
# By default, it connects via SSH to 'st5' using your ~/.ssh/config 
# and configures the internal IP 131.180.125.57
./crdb/tracing/start_tracing_st.sh

# Or provide your own settings if your SSH configuration differs:
# ./crdb/tracing/start_tracing_st.sh -n st5 -u your_user -i target_ip -d 60s
```

3. **Open the Jaeger UI on your local browser.**
Since the ST cluster is on a private network, you cannot open the IP directly. Instead, create an SSH tunnel to securely forward Jaeger's UI port to your local machine.

Run this command in a new terminal window on **your local machine**:
```bash
# This securely forwards port 16686 from st5 to your local Mac
ssh -N -L 16686:localhost:16686 st5
```

4. Now you can open **http://localhost:16686** in your browser!
Select `CockroachDB` as the Service, click **Find Traces**.

5. Tear down the remote tracing setup when you're done:
```bash
./crdb/tracing/stop_tracing_st.sh
```

### Analyzing Trace Aggregations

If you want to understand where the bulk of transaction time is spent across all transactions (e.g., "40% of the time is spent on 'Request range lease'"), you can use the provided Python script to query Jaeger's API directly.

Make sure your SSH tunnel is active (`ssh -N -L 16686:localhost:16686 st5`), and then run:

```bash
python3 crdb/tracing/aggregate_traces.py
```

This will fetch the latest 1000 traces from Jaeger and output a statistical summary of how much total time was spent on each operation type.

#### How to Interpret the Results

When looking at the output, keep in mind that **spans are hierarchical**. A top-level operation like `sql txn` encompasses the time of its child operations (like `ExecStmt`). Because the script aggregates *all* spans, parent spans and child spans will overlap in the total percentage.
## Useful Work vs. Distributed Overhead

When looking at tracing results, you can cleanly divide spans into **"Useful Work"** (actually reading, scanning, and writing data) vs **"Distributed Overhead"** (parsing SQL, planning execution paths, and routing network traffic).

### 1. "Useful Work" (Actual Data Reads/Writes)
These are the physical operations retrieving or mutating data on the underlying storage engine (Pebble). 
* **`/cockroach.roachpb.Internal/Batch`:** The exact moment the distributed engine hands Key-Value (KV) operations to the physical storage node to read or write the actual bytes on disk. This is the ultimate "useful work" span.
* **`colbatchscan` & `colindexjoin`:** The physical execution engine scanning over rows of data retrieved from the storage layer.

### 2. "Distributed Overhead" (Planning & Routing)
These are the taxes paid for using a distributed SQL database instead of a local storage file.
* **`optimizer` & `prepare stmt`:** Analyzing the SQL query, parsing the string, and generating an optimal execution plan.
* **`dist sender send` & `txn coordinator send`:** The routing layer figuring out which node across the cluster actually holds the data you are trying to read/write, and dispatching requests over the network.

*Note: Spans like `update-job`, `select-job`, and `write-job-info` are internal CockroachDB system noise (managing background maintenance tasks in the `system.jobs` table) and have nothing to do with your application workload.*

## Span Cheat Sheet

Here is a quick cheat sheet for the most common CockroachDB spans you will see:

| Span Name | Meaning & CRDB Context |
| :--- | :--- |
| **`sql txn`** | The root span representing the entire lifetime of a SQL transaction. This will almost always be the largest bucket of time. |
| **`ExecStmt`** / **`sql query`** | The execution of a single SQL statement (e.g., a `SELECT`, `UPDATE`, or `INSERT`) within a transaction. |
| **`flow`** / **`batch flow coordinator`** | Distributed SQL execution overhead (moving intermediate query results between nodes). |
| **`materializer`** | Distributed SQL execution phase that buffers and materializes intermediate query results. |
| **`colbatchscan`** | Time spent executing a vectorized scan over a batch of rows. |
| **`colindexjoin`** | Vectorized execution of an index join (looking up full rows using secondary index keys). |
| **`optimizer`** | Time spent by the query optimizer evaluating and generating physical execution plans. |
| **`prepare stmt`** | Time spent parsing, type-checking, and preparing a SQL statement. |
| **`tcp-serve`** | A long-lived TCP connection (e.g., from the client driver or benchmark worker). It spans the entire connection lifetime and is safely ignored as it is just idle wrapper time. |
| **`txn coordinator: waiting for reply`** | The transaction coordinator is waiting for network responses from other nodes. High time here strongly indicates **cross-region/network latency bottlenecks**. |
| **`txn coordinator send`** / **`dist sender send`** | Internal routing layer that splits and routes requests to the specific nodes hosting the appropriate data ranges. |
| **`/cockroach.roachpb.Internal/Batch`** | The lowest-level RPC execution of a KV batch request on a storage node. High self-time here means disk/storage bottleneck. |
| **`resolve intents`** / **`cleanup txn records`** | CockroachDB uses "intents" as write locks. When a transaction commits, it must asynchronously clean up (resolve) these intents. High time here means heavy write contention or large transactions. |
| **`Request range lease`** / **`Acquire lease`** | Time spent acquiring the Raft lease for a specific range of data so the node can serve reads/writes. This is pure coordination overhead. |
| **`stats.Refresher: maybeRefreshStats`** | Background job that automatically collects and refreshes table statistics for the SQL optimizer. Can safely be ignored. |
| **`list-tenants`** | Background job periodically listing active tenants on the cluster. Can safely be ignored. |
| **`event-log`** / **`event-log-save`** | Internal CRDB background telemetry and logging. Generally ignorable. |
| **`kv.grpc.Sender`** | Time spent executing a KV batch request over the network via gRPC. |
| **`raft process command`** | Time spent processing a command through the Raft consensus protocol (replicating data to other nodes). |

*For deeper dives into specific spans, you can cross-reference the [CockroachDB Architecture Documentation](https://www.cockroachlabs.com/docs/stable/architecture/overview) to understand the transaction lifecycle.*
