import argparse
import csv
import json
import os
import subprocess
import time
import urllib.error
import urllib.request
from collections import defaultdict
from datetime import datetime


def fetch_traces(jaeger_url, service, limit, start_time=None, end_time=None):
    print(f"Fetching up to {limit} traces from {jaeger_url} for service '{service}'...")
    url = f"{jaeger_url}/api/traces?service={service}&limit={limit}"
    if start_time:
        url += f"&start={start_time}"
    if end_time:
        url += f"&end={end_time}"
    
    try:
        req = urllib.request.Request(url)
        with urllib.request.urlopen(req) as response:
            data = json.loads(response.read().decode('utf-8'))
    except urllib.error.URLError as e:
        print(f"Error: Could not connect to Jaeger at {jaeger_url}. ({e.reason})")
        print("Make sure your SSH tunnel is running! (e.g. ssh -N -L 16686:localhost:16686 st5) or the local container is up.")
        exit(1)
        
    return data.get('data', [])

def aggregate_traces(traces):
    if not traces:
        print("No traces found!")
        return

    total_traces = len(traces)
    op_durations = defaultdict(list)
    op_self_durations = defaultdict(list)
    total_wall_clock_time = 0

    print(f"Aggregating {total_traces} traces...\n")

    for trace in traces:
        spans = trace.get('spans', [])
        if not spans:
            continue
            
        # Find all 'sql txn' spans to represent the true transaction wall clock time
        has_txn = False
        txn_time_in_trace = 0
        for span in spans:
            if span.get('operationName') == 'sql txn':
                has_txn = True
                txn_time_in_trace += span.get('duration', 0) / 1000.0
                
        # If this trace isn't a SQL transaction (e.g. background job), ignore it entirely
        if not has_txn:
            continue
            
        total_wall_clock_time += txn_time_in_trace

        # Build parent-child relationships
        children_map = defaultdict(list)
        for span in spans:
            for ref in span.get('references', []):
                if ref.get('refType') == 'CHILD_OF':
                    parent_id = ref.get('spanID')
                    children_map[parent_id].append(span)

        for span in spans:
            op_name = span.get('operationName', 'unknown')
            span_id = span.get('spanID')
            children = children_map.get(span_id, [])
            
            # Duration is in microseconds
            duration_ms = span.get('duration', 0) / 1000.0 
            
            # Compute self time by merging child intervals
            parent_start = span.get('startTime', 0)
            parent_end = parent_start + span.get('duration', 0)
            
            intervals = []
            for c in children:
                c_start = c.get('startTime', 0)
                c_end = c_start + c.get('duration', 0)
                intervals.append((c_start, c_end))
                
            intervals.sort()
            merged = []
            for interval in intervals:
                if not merged:
                    merged.append(interval)
                else:
                    prev_start, prev_end = merged[-1]
                    if interval[0] <= prev_end:
                        merged[-1] = (prev_start, max(prev_end, interval[1]))
                    else:
                        merged.append(interval)
                        
            children_duration = 0
            for start, end in merged:
                actual_start = max(parent_start, start)
                actual_end = min(parent_end, end)
                if actual_end > actual_start:
                    children_duration += (actual_end - actual_start)
                    
            self_time_ms = max(0, span.get('duration', 0) - children_duration) / 1000.0
            
            op_durations[op_name].append(duration_ms)
            op_self_durations[op_name].append(self_time_ms)

    if total_wall_clock_time == 0:
        print("Total wall clock time is 0. No data to aggregate.")
        return

    # Calculate statistics
    stats = []
    for op_name, durations in op_durations.items():
        count = len(durations)
        total_time = sum(durations)
        avg_time = total_time / count
        percentage = (total_time / total_wall_clock_time) * 100
        
        self_durations = op_self_durations[op_name]
        total_self_time = sum(self_durations)
        self_percentage = (total_self_time / total_wall_clock_time) * 100
        
        stats.append({
            'operationName': op_name,
            'count': count,
            'percentage': percentage,
            'self_percentage': self_percentage,
            'avg_time_ms': avg_time,
            'total_time_ms': total_time,
            'self_time_ms': total_self_time
        })

    # Sort by total time descending
    stats.sort(key=lambda x: x['total_time_ms'], reverse=True)

    print(f"{'Operation Name':<45} | {'Count':<8} | {'% Total':<8} | {'% Self':<8} | {'Avg (ms)':<10} | {'Total (ms)':<10} | {'Self (ms)':<10}")
    print("-" * 120)
    
    total_count = 0
    sum_total_time = 0
    sum_self_time = 0
    sum_self_percentage = 0
    
    for stat in stats:
        total_count += stat['count']
        sum_total_time += stat['total_time_ms']
        sum_self_time += stat['self_time_ms']
        sum_self_percentage += stat['self_percentage']
        print(f"{stat['operationName']:<45} | {stat['count']:<8} | {stat['percentage']:>7.2f}% | {stat['self_percentage']:>7.2f}% | {stat['avg_time_ms']:>10.2f} | {stat['total_time_ms']:>10.2f} | {stat['self_time_ms']:>10.2f}")

    print("-" * 120)
    print(f"{'TOTAL':<45} | {total_count:<8} | {'-':>8} | {sum_self_percentage:>7.2f}% | {'-':>10} | {sum_total_time:>10.2f} | {sum_self_time:>10.2f}")
    print("-" * 120)
    print(f"Total Wall-Clock Time (Root Spans): {total_wall_clock_time:.2f} ms across {total_traces} traces.")
    print("Note: '% Total' includes time spent in child operations, so it will overlap and exceed 100%.")
    print("      '% Self' isolates the exact bottleneck by subtracting the time spent waiting on child operations.\n")

    # Write to CSV
    output_dir = os.path.join("crdb", "tracing", "crdb_tracing_data_aggregates")
    os.makedirs(output_dir, exist_ok=True)
    
    timestamp_str = datetime.now().strftime("%Y%m%d_%H%M%S")
    csv_filename = os.path.join(output_dir, f"trace_aggregation_{timestamp_str}.csv")
    
    with open(csv_filename, mode='w', newline='') as file:
        writer = csv.writer(file)
        writer.writerow(['Operation Name', 'Count', '% Total', '% Self', 'Avg Time (ms)', 'Total Time (ms)', 'Self Time (ms)'])
        for stat in stats:
            writer.writerow([stat['operationName'], stat['count'], f"{stat['percentage']:.2f}%", f"{stat['self_percentage']:.2f}%", f"{stat['avg_time_ms']:.2f}", f"{stat['total_time_ms']:.2f}", f"{stat['self_time_ms']:.2f}"])
        writer.writerow(['TOTAL', total_count, '-', f"{sum_self_percentage:.2f}%", '-', f"{sum_total_time:.2f}", f"{sum_self_time:.2f}"])
            
    print(f"✅ Saved trace aggregation results to: {csv_filename}")

if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Aggregate CockroachDB traces from Jaeger.")
    parser.add_argument("--url", default="http://localhost:16686", help="Jaeger UI URL (default: http://localhost:16686)")
    parser.add_argument("--service", default="CockroachDB", help="Service name in Jaeger (default: CockroachDB)")
    parser.add_argument("--limit", type=int, default=1000000, help="Max number of traces to fetch (default: 1000000)")
    parser.add_argument("--run-cmd", type=str, help="Automatically run a command, capture its start/end times, and fetch those traces")
    
    args = parser.parse_args()
    
    start_time = None
    end_time = None
    
    if args.run_cmd:
        print(f"Executing workload command: {args.run_cmd}")
        # Add a small buffer to start time to ensure we catch everything
        start_time = int(time.time() * 1000000) - 1000000 
        
        try:
            subprocess.run(args.run_cmd, shell=True, check=True)
        except subprocess.CalledProcessError as e:
            print(f"Error: Workload command failed with exit code {e.returncode}")
            exit(1)
            
        end_time = int(time.time() * 1000000) + 1000000
        print(f"\nWorkload finished. Filtering traces between {start_time} and {end_time}...\n")
        # Give Jaeger a few seconds to ingest the final traces
        time.sleep(2)
    
    traces = fetch_traces(args.url, args.service, args.limit, start_time, end_time)
    aggregate_traces(traces)
