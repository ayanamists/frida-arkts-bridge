import argparse
import json
from pathlib import Path

import frida


def main():
    parser = argparse.ArgumentParser(description="Inspect and call a Counter in the embedded Gadget example.")
    parser.add_argument("--endpoint", default="127.0.0.1:27042", help="HDC-forwarded Gadget host and port")
    args = parser.parse_args()

    example = Path(__file__).resolve().parent
    source = (example.parents[1] / "build" / "index.js").read_text(encoding="utf-8")
    source += "\n" + (example / "probe.js").read_text(encoding="utf-8")

    device = frida.get_device_manager().add_remote_device(args.endpoint)
    processes = device.enumerate_processes()
    if len(processes) != 1:
        raise SystemExit(f"Expected a single embedded Gadget target, found {len(processes)}")
    session = device.attach(processes[0].pid)
    try:
        script = session.create_script(source, name="arkts-counter", runtime="qjs")
        script.load()
        try:
            print(json.dumps(script.exports_sync.run()))
        finally:
            script.unload()
    finally:
        session.detach()


if __name__ == "__main__":
    main()
