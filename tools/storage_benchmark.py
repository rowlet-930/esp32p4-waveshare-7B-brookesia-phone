"""Board-side filesystem, RAM-only HTTP, and real file-transfer benchmarks.

Uses only the Python standard library. No proxy, format, raw-sector writes, or
existing-file modifications. Requires the development benchmark firmware for
--suite all; --suite files works with the original file-manager firmware.
"""
import argparse
import base64
from datetime import datetime, timezone
import hashlib
import http.client
import json
import os
from pathlib import Path
import statistics
import time
from urllib.parse import urlencode, urlsplit
import uuid


def encoded(text):
    return base64.urlsafe_b64encode(text.encode()).decode().rstrip("=")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", help="Device URL, e.g. http://BOARD_IP")
    parser.add_argument("--suite", choices=("all", "files", "local", "network"), default="all")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--bytes", type=int, default=1024 * 1024)
    parser.add_argument("--chunks", type=int, nargs="+", default=[512, 4096, 16384, 65536])
    parser.add_argument("--volumes", choices=("internal", "sd"), nargs="+", default=["internal", "sd"])
    parser.add_argument("--pattern", choices=("random", "a5", "5a", "zero", "ff"), default="random",
                        help="File-transfer payload; a5/5a exercise toggling SD data lines")
    parser.add_argument("--rx-chunk", type=int, default=16384)
    upload_policy = parser.add_mutually_exclusive_group()
    upload_policy.add_argument("--bulk", action="store_true", help="Enable NOR FAT/WL erase batching")
    upload_policy.add_argument("--default-upload", action="store_true", help="Use the firmware upload policy without an override header")
    parser.add_argument("--tx-chunk", type=int, default=4096)
    parser.add_argument("--output", type=Path, default=Path("build/storage-benchmark/results.json"))
    args = parser.parse_args()
    minimum_bytes = 1 if args.suite == "files" else 65536
    if args.rounds < 1 or args.bytes < minimum_bytes or args.bytes > 8 * 1024 * 1024:
        parser.error(f"rounds >= 1 and {minimum_bytes} <= bytes <= 8388608 required")
    for chunk in args.chunks + [args.rx_chunk, args.tx_chunk]:
        if chunk < 512 or chunk > 524288 or chunk % 512 or (args.suite != "files" and args.bytes % chunk):
            parser.error("chunks must be 512-byte multiples, <= 524288, and divide bytes")
    base = urlsplit(args.base)
    if base.scheme != "http" or not base.hostname:
        parser.error("An http:// device URL is required")
    result = {"base": args.base, "utc": datetime.now(timezone.utc).isoformat(),
              "suite": args.suite, "bytes": args.bytes, "rounds": args.rounds,
              "volumes": args.volumes, "chunks": args.chunks, "pattern": args.pattern,
              "rx_chunk": args.rx_chunk, "tx_chunk": args.tx_chunk, "bulk": args.bulk,
              "default_upload": args.default_upload, "samples": []}
    args.output.parent.mkdir(parents=True, exist_ok=True)

    def save():
        args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")

    def request(method, path, body=None, headers=None):
        connection = http.client.HTTPConnection(base.hostname, base.port or 80, timeout=180)
        started = time.perf_counter()
        try:
            connection.request(method, path, body=body, headers=headers or {})
            response = connection.getresponse()
            data = response.read()
            elapsed = time.perf_counter() - started
            if response.status != 200:
                raise RuntimeError(f"{method} {path}: HTTP {response.status}: {data[:400]!r}")
            return data, elapsed, dict(response.getheaders())
        finally:
            connection.close()

    def sample(row):
        result["samples"].append(row)
        save()
        print(json.dumps(row, ensure_ascii=False), flush=True)

    def benchmark(mode, chunk, volume=None, body=None):
        query = {"mode": mode, "bytes": args.bytes, "chunk": chunk}
        if volume:
            query["v"] = volume
        if args.bulk:
            query["bulk"] = "1"
        return request("POST", "/api/storage/benchmark?" + urlencode(query), body,
                       {"X-Storage-Request": "1", "Content-Type": "application/octet-stream"})

    try:
        _, _, headers = request("GET", "/")
        result["firmware_sha256"] = headers.get("X-Firmware-SHA256")
        volumes = args.volumes
        if args.suite in ("all", "local", "files"):
            result["volumes_before"] = {v: json.loads(request("GET", f"/api/files?v={v}")[0]) for v in volumes}
            save()

        if args.suite in ("all", "local"):
            for volume in volumes:
                for chunk in args.chunks:
                    for repeat in range(args.rounds):
                        data, elapsed, _ = benchmark("local", chunk, volume)
                        row = json.loads(data)
                        assert row["verified"] and row["cleaned"]
                        row.update(round=repeat + 1, request_s=elapsed,
                                   write_KiB_s=args.bytes * 1e6 / row["write_total_us"] / 1024,
                                   read_KiB_s=args.bytes * 1e6 / row["read_io_us"] / 1024)
                        sample(row)

        if args.suite in ("all", "network"):
            payload = b"\x5a" * args.bytes
            for repeat in range(args.rounds):
                data, elapsed, _ = benchmark("rx", args.rx_chunk, body=payload)
                row = json.loads(data)
                row.update(round=repeat + 1, host_s=elapsed,
                           KiB_s=args.bytes / elapsed / 1024,
                           device_KiB_s=args.bytes * 1e6 / row["elapsed_us"] / 1024)
                sample(row)
                data, elapsed, _ = benchmark("tx", args.tx_chunk)
                assert data == payload, "RAM-only download content mismatch"
                sample(dict(mode="tx", round=repeat + 1, bytes=len(data), host_s=elapsed,
                            KiB_s=len(data) / elapsed / 1024, verified=True))

        if args.suite in ("all", "files"):
            # Distinct data across the complete file; compare SHA-256 after download.
            patterns = {"a5": 0xa5, "5a": 0x5a, "zero": 0, "ff": 0xff}
            payload = os.urandom(args.bytes) if args.pattern == "random" else bytes([patterns[args.pattern]]) * args.bytes
            digest = hashlib.sha256(payload).hexdigest()
            for volume in volumes:
                for repeat in range(args.rounds):
                    name = "bench-http-" + uuid.uuid4().hex + ".bin"
                    result.setdefault("test_files", []).append({"volume": volume, "name": name})
                    save()
                    uploaded = False
                    try:
                        headers = {"X-Storage-Request": "1", "X-File-Name": encoded(name),
                                   "Content-Type": "application/octet-stream"}
                        if not args.default_upload:
                            headers["X-NOR-Bulk"] = "1" if args.bulk else "0"
                        _, elapsed, _ = request("POST", f"/api/files?v={volume}&a=upload", payload, headers)
                        uploaded = True
                        upload_row = dict(mode="file_upload", volume=volume, round=repeat + 1,
                                          bytes=args.bytes, host_s=elapsed, KiB_s=args.bytes / elapsed / 1024)
                        data, elapsed, _ = request("GET", f"/api/files/download?v={volume}&p={encoded(name)}")
                        assert len(data) == args.bytes and hashlib.sha256(data).hexdigest() == digest, "File readback mismatch"
                        upload_row["verified"] = True
                        sample(upload_row)
                        sample(dict(mode="file_download", volume=volume, round=repeat + 1,
                                    bytes=len(data), host_s=elapsed, KiB_s=len(data) / elapsed / 1024,
                                    verified=True, sha256=digest))
                    finally:
                        if uploaded:
                            request("POST", f"/api/files?v={volume}&a=delete&p={encoded(name)}", b"",
                                    {"X-Storage-Request": "1"})

        if "volumes_before" in result:
            result["volumes_after"] = {v: json.loads(request("GET", f"/api/files?v={v}")[0]) for v in volumes}
            for volume in volumes:
                assert result["volumes_after"][volume] == result["volumes_before"][volume], "Volume listing or free space changed"
            result["cleanup_verified"] = True
        result["passed"] = True
    except Exception as error:
        result["passed"] = False
        result["error"] = str(error)
        raise
    finally:
        save()
        groups = {}
        for row in result["samples"]:
            key = (row["mode"], row.get("volume", ""), row.get("chunk", 0))
            groups.setdefault(key, []).append(row)
        for key, rows in groups.items():
            metrics = [k for k in rows[0] if k.endswith("KiB_s")]
            print(key, {k: round(statistics.median(r[k] for r in rows), 2) for k in metrics}, flush=True)
        print("Results:", args.output.resolve(), flush=True)


if __name__ == "__main__":
    main()
