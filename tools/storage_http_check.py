"""Verify storage uploads with short tails and downloads with byte ranges on a board."""
import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
from urllib.parse import urlsplit
import uuid

from storage_benchmark import encoded


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base")
    parser.add_argument("--output", type=Path, default=Path("build/storage-benchmark/http-check.json"))
    parser.add_argument("--diagnostics", action="store_true", help="Also check benchmark parameter bounds")
    upload_policy = parser.add_mutually_exclusive_group()
    upload_policy.add_argument("--bulk", action="store_true", help="Exercise the NOR erase-batching path")
    upload_policy.add_argument("--default-upload", action="store_true", help="Use the firmware upload policy")
    args = parser.parse_args()
    base = urlsplit(args.base)
    if base.scheme != "http" or not base.hostname:
        parser.error("An http:// device URL is required")
    result = {"base": args.base, "cases": [], "passed": False, "bulk": args.bulk,
              "default_upload": args.default_upload}
    args.output.parent.mkdir(parents=True, exist_ok=True)

    def save():
        args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")

    def request(method, path, body=None, headers=None, status=200):
        connection = http.client.HTTPConnection(base.hostname, base.port or 80, timeout=60)
        try:
            connection.request(method, path, body, headers or {})
            response = connection.getresponse()
            data = response.read()
            assert response.status == status, (method, path, response.status, data[:300])
            return data, dict(response.getheaders())
        finally:
            connection.close()

    def listings():
        return {v: json.loads(request("GET", f"/api/files?v={v}")[0]) for v in ("internal", "sd")}

    try:
        result["firmware_sha256"] = request("GET", "/")[1].get("X-Firmware-SHA256")
        before = listings()
        payload = os.urandom(65537)
        sizes = [0, 1, 511, 512, 513, 4095, 4096, 4097, 16383, 16384, 16385,
                 32767, 32768, 32769, 65537]
        for volume in ("internal", "sd"):
            for size in sizes:
                name = "probe-" + uuid.uuid4().hex + ".bin"
                params = f"v={volume}&p={encoded(name)}"
                uploaded = False
                try:
                    headers = {"X-Storage-Request": "1", "X-File-Name": encoded(name),
                               "Content-Type": "application/octet-stream"}
                    if not args.default_upload:
                        headers["X-NOR-Bulk"] = "1" if args.bulk else "0"
                    request("POST", f"/api/files?v={volume}&a=upload", payload[:size], headers)
                    uploaded = True
                    data, _ = request("GET", "/api/files/download?" + params)
                    assert data == payload[:size], (volume, size, "short-tail readback mismatch")
                    result["cases"].append(dict(volume=volume, bytes=size, kind="full",
                                                sha256=hashlib.sha256(data).hexdigest()))
                    if size == len(payload):
                        for text, first, last in (("bytes=13-4123", 13, 4123),
                                                  ("bytes=32765-32774", 32765, 32774),
                                                  ("bytes=-17", size - 17, size - 1)):
                            data, headers = request("GET", "/api/files/download?" + params,
                                                    headers={"Range": text}, status=206)
                            assert data == payload[first:last + 1], (volume, text, "range data mismatch")
                            assert headers.get("Content-Range") == f"bytes {first}-{last}/{size}"
                            result["cases"].append(dict(volume=volume, kind="range", range=text))
                        data, _ = request("GET", "/api/files/download?" + params,
                                          headers={"Range": f"bytes={size}-"}, status=416)
                        assert not data
                        result["cases"].append(dict(volume=volume, kind="range_out_of_bounds"))
                finally:
                    if uploaded:
                        request("POST", "/api/files?" + params + "&a=delete", b"",
                                {"X-Storage-Request": "1"})
                save()
                print("PASS", volume, size, flush=True)
        if args.diagnostics:
            cases = [
                ("mode=local&v=internal&bytes=1048576&chunk=4096", {}),
                ("mode=local&v=bad&bytes=1048576&chunk=4096", {"X-Storage-Request": "1"}),
                ("mode=local&v=internal&bytes=16777216&chunk=4096", {"X-Storage-Request": "1"}),
                ("mode=local&v=internal&bytes=1048576&chunk=513", {"X-Storage-Request": "1"}),
            ]
            for query, headers in cases:
                request("POST", "/api/storage/benchmark?" + query, b"", headers, status=400)
                result["cases"].append(dict(kind="benchmark_invalid", query=query))
        assert listings() == before, "Directory listing or free space changed"
        result.update(passed=True, cleanup_verified=True, case_count=len(result["cases"]))
    except Exception as error:
        result["error"] = str(error)
        raise
    finally:
        save()
        print("Results:", args.output.resolve(), flush=True)


if __name__ == "__main__":
    main()
