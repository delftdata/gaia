import base64
import os
import time

from google.auth.credentials import AnonymousCredentials
from google.cloud import spanner

# Connect via Docker bridge (this script runs in a container, targeting the host where Omni runs)
os.environ["SPANNER_EMULATOR_HOST"] = "host.docker.internal:30000"
client = spanner.Client(project="default", credentials=AnonymousCredentials())

config_name = f"{client.project_name}/instanceConfigs/emulator-config"
instance = client.instance("default", configuration_name=config_name)

if not instance.exists():
    instance.create().result(120)

database = instance.database("geo-bench")
if not database.exists():
    print("Creating geo-bench database and usertable schema...")
    database.create().result(120)
    database.update_ddl(["CREATE TABLE usertable (ycsb_key INT64 NOT NULL, field0 BYTES(MAX)) PRIMARY KEY (ycsb_key)"]).result(120)

print("Populating 1,000 rows for YCSB test...")
with database.batch() as batch:
    for i in range(1000):
        batch.insert_or_update(
            table="usertable",
            columns=("ycsb_key", "field0"),
            values=[(i, base64.b64encode(b"test_data"))]
        )
print("Initialization complete!")
