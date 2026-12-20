"""Check relocation and dynamic backends without a model or a listening socket."""

import ctypes
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def check_backends(bin_dir):
    for pattern in ("libggml-cpu-*.so", "libggml-rpc.so", "libggml-base.so", "libllama.so"):
        if not any(path.is_file() for path in bin_dir.glob(pattern)):
            raise RuntimeError(f"No {pattern} in {bin_dir}")
    for lib in bin_dir.glob("*.so*"):
        if not lib.is_file() or lib.resolve().parent != bin_dir:
            raise RuntimeError(f"Broken or external library link: {lib}")

    # The release ggml loader silently skips modules that cannot be loaded.
    ggml = ctypes.CDLL(str(bin_dir / "libggml.so"))
    ggml.ggml_backend_load_all_from_path.argtypes = [ctypes.c_char_p]
    ggml.ggml_backend_load_all_from_path.restype = None
    ggml.ggml_backend_load_all_from_path(os.fsencode(bin_dir))
    ggml.ggml_backend_reg_by_name.argtypes = [ctypes.c_char_p]
    ggml.ggml_backend_reg_by_name.restype = ctypes.c_void_p
    for backend in (b"CPU", b"RPC"):
        if not ggml.ggml_backend_reg_by_name(backend):
            raise RuntimeError(f"{backend.decode()} did not load from {bin_dir}")


def check_package(root, cmake, build, config):
    prefix = root / "install"
    unpacked = root / "unpacked"
    unpacked.mkdir()
    archive = root / "swarm.tar"
    options = ["--config", config] if config else []
    subprocess.run([cmake, "--install", build, "--prefix", prefix, *options], check=True)
    subprocess.run([cmake, "-E", "tar", "cf", archive, "--format=gnutar", "bin"], cwd=prefix, check=True)
    subprocess.run([cmake, "-E", "tar", "xf", archive], cwd=unpacked, check=True)

    bin_dir = unpacked / "bin"
    check_backends(bin_dir)
    env = {"PATH": os.defpath, "HOME": str(root), "OMP_NUM_THREADS": "1"}
    for tool in ("swarm", "llama-server"):
        subprocess.run([bin_dir / tool, "--version"], cwd=root, env=env, check=True, timeout=5)

    log = root / "rpc.log"
    subprocess.run(
        [bin_dir / "swarm-agent-rpc-launcher", log, bin_dir / "ggml-rpc-server", "--help"],
        cwd=root, env=env, check=True, timeout=5,
    )
    if "--host" not in log.read_text():
        raise RuntimeError(f"Unexpected RPC help: {log.read_text()}")


if __name__ == "__main__":
    for key in ("DESTDIR", "GGML_BACKEND_PATH"):
        os.environ.pop(key, None)
    with tempfile.TemporaryDirectory(prefix="swarm-package-", dir=Path.cwd()) as directory:
        check_package(Path(directory).resolve(), *sys.argv[1:])
