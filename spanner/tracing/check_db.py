import os

from google.auth.credentials import AnonymousCredentials
from google.cloud import spanner

os.environ["SPANNER_EMULATOR_HOST"] = "localhost:30000"
client = spanner.Client(project="default", credentials=AnonymousCredentials())
instance = client.instance("default")

if not instance.exists():
    print("Instance does not exist!")
else:
    print("Instance exists. Databases:")
    for db in instance.list_databases():
        print(f" - {db.name}")
