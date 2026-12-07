import hashlib
import json
import pathlib
import platform
import re
import subprocess
import sys

artifacts, raw = map(pathlib.Path, sys.argv[1:])
out = pathlib.Path(__file__).resolve().parent
repo = out.parents[1]
llama_commit = "cd959bae99ff4bed22bef2604f45241c09bbb8c8"
digests = {
    "build/bin/llama-server": "40c194efe5adfc9ab1929a886e24bf74bdf37d14cd6a835e6e9a566d4f58f064",
    "build/bin/ggml-rpc-server": "b8c94a5e2a6d66c8689fcb5a450389c23e920688bf68fb3915bb1b0125a36bb2",
    "Qwen3-0.6B-Q3_K_M.gguf": "30bb9f9222cf58c076277879881a24e7127a10be32076d76d8c70f8defc01f5d",
}
files = {}
for name, expected in digests.items():
    path = artifacts / name
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    assert digest == expected, name
    files[name] = dict(bytes=path.stat().st_size, sha256=digest)

def command(*args):
    return subprocess.check_output(args, cwd=repo, text=True).strip()

assert command("git", "ls-tree", "HEAD", "external/llama").split()[2] == llama_commit
rows = json.loads((raw / "results.json").read_text())
assert [row["case"] for row in rows] == ["cpu", "one", "equal", "skew", "reverse", "near-full", "full"]
with (out / "runtime.txt").open("w") as evidence:
    for row in rows:
        name = row["case"]
        placement = {int(layer): dev.rstrip(",") for layer, dev in row["placement"].items()}
        expected = {layer: "CPU" for layer in range(29)}
        ngl, order = row["ngl"], row["order"]
        if ngl:
            flags = row["flags"]
            weights = list(map(int, flags[flags.index("--tensor-split") + 1].split(",")))
            for j in range(ngl):
                index = next(i for i in range(len(weights))
                             if j * sum(weights) < ngl * sum(weights[:i + 1]))
                expected[29 - ngl + j] = f"RPC{index}"
        assert placement == expected, name
        assert row["probe"]["status"] == 200 and row["probe"]["tokens"] == 4
        row["placement"] = placement
        row["output_device"] = placement[28]
        row["output_peer"] = "CPU" if not order else order[int(placement[28][3:])]
        row["expected_placement_matches"] = True
        evidence.write(f"[{name}]\n")
        budget = {}
        log = (raw / f"{name}.log").read_text().splitlines()
        selectors = ("model buffer size", "KV buffer size", "rotation buffer size",
                     "compute buffer size", "output buffer size")
        relevant = [line for line in log if any(f"{kind} =" in line for kind in selectors)]
        for line in relevant:
            match = re.search(r"(CPU(?:_[A-Z]+)?|RPC\d+\[127\.0\.0\.1:(\d+)\])\s+"
                              r"(model|KV|rotation|compute|output) buffer size\s*=\s*([\d.]+) MiB", line)
            if match:
                device, port, kind, size = match.groups()
                peer = next(k for k, v in row["peer_ports"].items() if v == int(port)) if port else "CPU"
                buffers = budget.setdefault(peer, {})
                buffers[kind] = round(buffers.get(kind, 0) + float(size), 2)
        for buffers in budget.values():
            buffers["sum"] = round(sum(buffers.values()), 2)
        row["observed_buffers_mib"] = budget
        for line in dict.fromkeys(row.pop("evidence") + relevant):
            evidence.write(line.rstrip() + "\n")
        for peer, fault in row.get("faults", {}).items():
            positive = set()
            for line in fault["sockets_during"]:
                queue, _, local, remote, *_ = line.split()
                addr = int(local.split(":")[-1])
                if int(queue) > 0 and "ggml-rpc-server" in line:
                    positive.add(addr)
            assert positive == {row["peer_ports"][peer]}
            assert fault["probe"]["timeout"] and fault["recovery"]["tokens"] == 4
            fault["inferred_peer"] = peer
            evidence.write(f"fault {peer}: {fault['probe']}\n")
            evidence.write("\n".join(fault["sockets_during"]) + "\n")
        if name != rows[-1]["case"]:
            evidence.write("\n")

manifest = {
    "experiment": "E-03c",
    "project_commit": command("git", "rev-parse", "HEAD"),
    "llama_commit": llama_commit,
    "platform": dict(os=platform.freedesktop_os_release()["PRETTY_NAME"],
                     kernel=platform.release(), architecture=platform.machine()),
    "artifacts": files,
    "output_weight_payload": dict(tensor="token_embd.weight", type="Q6_K", bytes=151936*1024//256*210),
    "rpc_flags": ["-H", "127.0.0.1", "-p", "<peer_port>", "-t", "2"],
    "cases": rows,
    "limits": ["single physical host", "no LAN measurements", "Qwen3-30B-A3B untested",
               "fault identification limited to SIGSTOP with queued TCP data",
               "buffer totals are not RSS or cgroup limits", "no automatic initiator state test"],
}
(out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
