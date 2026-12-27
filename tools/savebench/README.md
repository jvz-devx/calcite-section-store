# savebench

`savebench.py` times `save-all flush` of 1,024 changed chunks on a real server and measures the chunk storage it leaves. `profile.py` and `spans.py` say where the time of those saves goes. Each script's top says how to run it.

The script doesn't change once a baseline is recorded with it: results are only comparable within one version of it, on one machine.
