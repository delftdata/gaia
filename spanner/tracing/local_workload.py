import base64
import os
import random
import threading
import time

from google.auth.credentials import AnonymousCredentials
from google.cloud import spanner

os.environ["SPANNER_EMULATOR_HOST"] = "host.docker.internal:30000"

def worker_thread(client, duration, thread_id):
    instance = client.instance("default")
    database = instance.database("geo-bench")
    encoded_data = base64.b64encode(b"updated_data_from_python").decode('utf-8')
    end_time = time.time() + duration
    commits = 0
    while time.time() < end_time:
        try:
            key = random.randint(0, 999)
            with database.snapshot() as snapshot:
                results = snapshot.execute_sql(f"SELECT field0 FROM usertable WHERE ycsb_key = {key}")
                list(results) # force fetch
            
            with database.batch() as batch:
                batch.insert_or_update(
                    table="usertable",
                    columns=("ycsb_key", "field0"),
                    values=[(key, encoded_data)]
                )
            commits += 1
        except Exception as e:
            print(f"Thread {thread_id} error: {e}")
            time.sleep(0.1)
    
    print(f"Thread {thread_id} finished with {commits} commits.")

if __name__ == "__main__":
    client = spanner.Client(project="default", credentials=AnonymousCredentials())
    duration = 15
    threads = []
    
    print("Starting python YCSB workload...")
    for i in range(4):
        t = threading.Thread(target=worker_thread, args=(client, duration, i))
        t.start()
        threads.append(t)
        
    for t in threads:
        t.join()
        
    print("Workload complete.")
