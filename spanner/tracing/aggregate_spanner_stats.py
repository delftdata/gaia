import argparse
import csv
import os
import subprocess
import time
from datetime import datetime

from google.auth.credentials import AnonymousCredentials
from google.cloud import spanner


def get_spanner_stats(host, project_id, instance_id, database_id):
    os.environ["SPANNER_EMULATOR_HOST"] = host
    client = spanner.Client(project=project_id, credentials=AnonymousCredentials())
    instance = client.instance(instance_id)
    database = instance.database(database_id)

    print(f"Connecting to Spanner at {host}...")
    
    with database.snapshot() as snapshot:
        # Querying built-in statistics table
        query = """
        SELECT 
            text, 
            execution_count, 
            avg_latency_seconds, 
            avg_cpu_seconds 
        FROM SPANNER_SYS.QUERY_STATS_TOP_MINUTE 
        WHERE execution_count > 0
        ORDER BY avg_latency_seconds DESC
        LIMIT 50
        """
        try:
            results = snapshot.execute_sql(query)
            
            stats = []
            for row in results:
                text = row[0].replace('\n', ' ')
                text = text[:47] + "..." if len(text) > 50 else text
                count = row[1]
                latency_ms = row[2] * 1000
                cpu_ms = row[3] * 1000
                wait_ms = latency_ms - cpu_ms
                stats.append({
                    'query': text,
                    'count': count,
                    'latency_ms': latency_ms,
                    'cpu_ms': cpu_ms,
                    'wait_ms': wait_ms
                })

            if not stats:
                print("No recent query stats found. Ensure you run this script immediately after running a workload.")
                return

            print(f"{'Query Prefix':<50} | {'Count':<8} | {'Avg Latency (ms)':<18} | {'CPU Time (ms)':<15} | {'Wait/Coordination Time (ms)':<25}")
            print("-" * 125)
            
            total_count = 0
            total_latency = 0
            total_cpu = 0
            total_wait = 0
            
            for stat in stats:
                total_count += stat['count']
                
                total_latency += stat['latency_ms'] * stat['count']
                total_cpu += stat['cpu_ms'] * stat['count']
                total_wait += stat['wait_ms'] * stat['count']
                
                print(f"{stat['query']:<50} | {stat['count']:<8} | {stat['latency_ms']:>16.2f} | {stat['cpu_ms']:>13.2f} | {stat['wait_ms']:>25.2f}")
                
            print("-" * 125)
            
            # Print TOTAL row
            # Since these are averages, the Total row represents the SUM of total time across all executions
            print(f"{'TOTAL (Sum of all executions)':<50} | {total_count:<8} | {total_latency:>16.2f} | {total_cpu:>13.2f} | {total_wait:>25.2f}")
            print("-" * 125)
            
            if total_latency > 0:
                cpu_percent = (total_cpu / total_latency) * 100
                wait_percent = 100 - cpu_percent
                print(f"\nOverall Split: {cpu_percent:.1f}% CPU Execution vs {wait_percent:.1f}% Wait/Coordination Overhead\n")

            # Write to CSV
            output_dir = os.path.join("spanner", "tracing", "spanner_tracing_data_aggregates")
            os.makedirs(output_dir, exist_ok=True)
            
            timestamp_str = datetime.now().strftime("%Y%m%d_%H%M%S")
            csv_filename = os.path.join(output_dir, f"spanner_stats_aggregation_{timestamp_str}.csv")
            
            with open(csv_filename, mode='w', newline='') as file:
                writer = csv.writer(file)
                writer.writerow(['Query Prefix', 'Count', 'Avg Latency (ms)', 'CPU Time (ms)', 'Wait/Coordination Time (ms)'])
                for stat in stats:
                    writer.writerow([stat['query'], stat['count'], f"{stat['latency_ms']:.2f}", f"{stat['cpu_ms']:.2f}", f"{stat['wait_ms']:.2f}"])
                writer.writerow(['TOTAL (Sum of all executions)', total_count, f"{total_latency:.2f}", f"{total_cpu:.2f}", f"{total_wait:.2f}"])
                    
            print(f"✅ Saved Spanner query stats aggregation results to: {csv_filename}")
            
            print("\n==========================================")
            print("Extracting Transaction Stats...")
            print("==========================================")
            try:
                with database.snapshot() as txn_snapshot:
                    txn_query = "SELECT avg_commit_latency_seconds, avg_participants, execution_count FROM SPANNER_SYS.TXN_STATS_TOP_MINUTE WHERE execution_count > 0 ORDER BY avg_commit_latency_seconds DESC LIMIT 10"
                    txn_results = txn_snapshot.execute_sql(txn_query)
                    txn_rows = list(txn_results)
                
                print(f"{'Avg Commit Latency (ms)':<25} | {'Avg Participants':<20} | {'Count':<10}")
                print("-" * 60)
                
                # Append to CSV
                with open(csv_filename, mode='a', newline='') as file:
                    writer = csv.writer(file)
                    writer.writerow([])
                    writer.writerow(['--- TRANSACTION STATS ---'])
                    writer.writerow(['Avg Commit Latency (ms)', 'Avg Participants', 'Count'])
                    if txn_rows:
                        for row in txn_rows:
                            commit_ms = row[0] * 1000 if row[0] else 0
                            participants = row[1] if row[1] else 1
                            count = row[2] if row[2] else 0
                            print(f"{commit_ms:<25.2f} | {participants:<20.2f} | {count:<10}")
                            writer.writerow([f"{commit_ms:.2f}", f"{participants:.2f}", count])
                    else:
                        print("No recent transaction stats found in TXN_STATS_TOP_MINUTE.")
                        writer.writerow(['No stats found'])
            except Exception as txn_e:
                print(f"Could not extract TXN_STATS_TOP_MINUTE (may not be populated locally): {txn_e}")
                
            print("\n==========================================")
            print("Extracting Lock Stats...")
            print("==========================================")
            try:
                with database.snapshot() as lock_snapshot:
                    lock_query = "SELECT row_range_start_key, lock_wait_seconds, sample_lock_requests FROM SPANNER_SYS.LOCK_STATS_TOP_MINUTE WHERE lock_wait_seconds > 0 ORDER BY lock_wait_seconds DESC LIMIT 10"
                    lock_results = lock_snapshot.execute_sql(lock_query)
                    lock_rows = list(lock_results)
                
                print(f"{'Lock Wait (ms)':<20} | {'Lock Requests':<20} | {'Row Range':<40}")
                print("-" * 85)
                
                # Append to CSV
                with open(csv_filename, mode='a', newline='') as file:
                    writer = csv.writer(file)
                    writer.writerow([])
                    writer.writerow(['--- LOCK STATS ---'])
                    writer.writerow(['Lock Wait (ms)', 'Lock Requests', 'Row Range'])
                    if lock_rows:
                        for row in lock_rows:
                            wait_ms = row[1] * 1000 if row[1] else 0
                            requests = row[2] if row[2] else 0
                            range_key = str(row[0])[:38] + ".." if row[0] and len(str(row[0])) > 40 else str(row[0])
                            print(f"{wait_ms:<20.2f} | {requests:<20} | {range_key:<40}")
                            writer.writerow([f"{wait_ms:.2f}", requests, range_key])
                    else:
                        print("No recent lock contention found in LOCK_STATS_TOP_MINUTE.")
                        writer.writerow(['No stats found'])
            except Exception as lock_e:
                print(f"Could not extract LOCK_STATS_TOP_MINUTE (may not be populated locally): {lock_e}")
                
        except Exception as e:
            print(f"Error querying SPANNER_SYS tables: {e}")
            print("Note: Spanner Omni emulator might have limited support for SPANNER_SYS tables depending on the exact version.")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Pull query execution stats from Spanner.")
    parser.add_argument("--host", default="localhost:30000", help="Spanner emulator host (e.g., 131.180.125.40:30000)")
    parser.add_argument("--project", default="default")
    parser.add_argument("--instance", default="default")
    parser.add_argument("--db", default="geo-bench")
    parser.add_argument("--run-cmd", type=str, help="Automatically run a command before pulling stats")
    
    args = parser.parse_args()
    
    if args.run_cmd:
        print(f"Executing workload command: {args.run_cmd}")
        try:
            subprocess.run(args.run_cmd, shell=True, check=True)
        except subprocess.CalledProcessError as e:
            print(f"Error: Workload command failed with exit code {e.returncode}")
            exit(1)
            
        print("\nWorkload finished. Waiting a few seconds for SPANNER_SYS.QUERY_STATS_TOP_MINUTE to flush...\n")
        time.sleep(5)  # Wait for stats to flush to the top minute view
        
    get_spanner_stats(args.host, args.project, args.instance, args.db)
