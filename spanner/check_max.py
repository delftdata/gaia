import warnings

warnings.filterwarnings("ignore", category=FutureWarning)

import datetime
import os

from google.auth.credentials import AnonymousCredentials
from google.cloud import spanner

os.environ["SPANNER_EMULATOR_HOST"] = "localhost:30000"
client = spanner.Client(project="spanner-omni", credentials=AnonymousCredentials())
inst = client.instance("spanner-instance")
db = inst.database("geo-bench")

with db.snapshot() as snapshot:
    for row in snapshot.execute_sql("SELECT MAX(w_id) FROM warehouse"):
        timestamp = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
        print(f"[{timestamp}] Max warehouse ID: {row[0]}")
