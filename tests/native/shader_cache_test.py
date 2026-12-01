import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid


def require(cond, msg):
    if not cond:
        raise RuntimeError(msg)


def parse_kv(stdout):
    out = {}
    for line in stdout.splitlines():
        if line.startswith("MULLION-CACHE: ") and "=" in line:
            k, v = line.split("MULLION-CACHE: ", 1)[1].split("=", 1)
            out[k.strip()] = v.strip()
    return out


def run_once(exe, dylib, game_name, nonce):
    env = os.environ.copy()
    env["MULLION_LOG_PATH"] = "none"
    run = subprocess.run(
        [exe, dylib, game_name, nonce],
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        timeout=60,
        env=env,
    )
    require(run.returncode == 0, f"Run failed for {game_name!r}:\n{run.stdout}")
    return parse_kv(run.stdout), run.stdout


def main():
    helper = sys.argv[1]
    dylib = sys.argv[2]
    user_cache = subprocess.check_output(
        ["/usr/bin/getconf", "DARWIN_USER_CACHE_DIR"], text=True
    ).strip()
    require(user_cache and Path(user_cache).is_absolute(), "Invalid DARWIN_USER_CACHE_DIR")

    stem = f"mullion-cache-test-{uuid.uuid4().hex[:10]}"
    exe_name = f"{stem}.exe"
    steam_arg = f"123456/{exe_name}"
    sha16 = hashlib.sha256(exe_name.lower().encode()).hexdigest()[:16]
    game_key = f"steam-123456-{sha16}"
    game_dir = Path(user_cache) / "brinewell-shader-cache" / "mullion" / game_key
    metal_dir = game_dir / "metal"
    nonce = uuid.uuid4().hex[:8]

    require(not game_dir.exists(), f"Test dir already exists: {game_dir}")

    try:
        # 1. Cold run: compiles D3D11 compute shader, writes Metal cache, SQLite DB, D3D11 MTLBinaryArchive, meta.json
        cold_kv, cold_out = run_once(helper, dylib, steam_arg, nonce)
        require(
            Path(cold_kv["metal_cache"]).resolve() == metal_dir.resolve(),
            f"MTLGetShaderCachePath mismatch: got {cold_kv.get('metal_cache')} want {metal_dir}\n{cold_out}",
        )
        meta_path = game_dir / "meta.json"
        require(meta_path.is_file(), f"Missing meta.json at {meta_path}")
        meta = json.loads(meta_path.read_text())
        require(
            meta["backend"] == "mullion"
            and meta["gameKey"] == game_key
            and meta["displayName"] == exe_name
            and meta.get("steamAppId") == "123456",
            f"Unexpected meta.json: {meta}",
        )

        sqlite_dbs = [p for p in game_dir.glob("shaders_*.db") if p.stat().st_size > 0]
        archives = [p for p in game_dir.glob("pipelines_d3d11_*.metallib") if p.stat().st_size > 0]
        metal_files = [
            p for p in metal_dir.rglob("*")
            if p.is_file() and p.name != "mullion.lock" and p.stat().st_size > 0
        ]
        require(len(sqlite_dbs) > 0, f"No SQLite shader DB in {game_dir}")
        require(len(archives) > 0, f"No D3D11 MTLBinaryArchive in {game_dir}")
        require(len(metal_files) > 0, f"No Metal cache files in {metal_dir}")

        # Plant a stale gpuarchiver-* dir to verify warm run cleans it via remove_archive_folders()
        stale_ga = metal_dir / "gpuarchiver-999999"
        stale_ga.mkdir(mode=0o700, exist_ok=True)
        (stale_ga / "dummy").write_bytes(b"stale")

        # 2. Warm run (second process): reuses caches and cleans stale gpuarchiver-*
        warm_kv, warm_out = run_once(helper, dylib, steam_arg, nonce)
        require(
            Path(warm_kv["metal_cache"]).resolve() == metal_dir.resolve(),
            f"Warm run metal_cache mismatch: {warm_kv}\n{warm_out}",
        )
        # Wait briefly for async utility queue cleanup of stale gpuarchiver dir
        import time
        for _ in range(40):
            if not stale_ga.exists():
                break
            time.sleep(0.05)
        require(not stale_ga.exists(), f"Stale gpuarchiver dir was not cleaned: {stale_ga}")

        print(
            f"MULLION-NATIVE-CACHE: cold={cold_kv.get('compile_us')}us "
            f"warm={warm_kv.get('compile_us')}us "
            f"dbs={len(sqlite_dbs)} archives={len(archives)} metal_files={len(metal_files)}"
        )
        print("MULLION-NATIVE-CACHE: PASS")
    finally:
        shutil.rmtree(game_dir, ignore_errors=True)


if __name__ == "__main__":
    main()
