"""Stage the pinned sherpa-onnx C API and offline Zipformer keyword model."""
import argparse
import hashlib
import shutil
import tarfile
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RELEASES = "https://github.com/k2-fsa/sherpa-onnx/releases/download/"
MODEL = "sherpa-onnx-kws-zipformer-zh-en-3M-2025-12-20"
RUNTIMES = {
    "windows": ("v2.0.4", "584fab7e0a2e5efc2655fcf181f5949bf2fb506fbec0994c042cdf57b3ed277b",
                "win-x64-shared-MD-Release-no-tts-lib",
                "ef80beb418fa56d12c5863397848de3b3dd4fac1e61b7f8dc682174f1ea30ae4"),
    # Newer ONNX Runtime 1.28.2 crashes during library load under ARM64 translation.
    "android": ("v1.12.31", "3ca64ce5af66d965fb2cd7cabbfc187d88808f4b65015c1439b47014825def25",
                "android",
                "34f88a48fb5f46482a0436e5992f8d88d1d5d5992c25bcc5ef9bae5b3143aa36"),
}


def fetch(cache, url, digest):
    target = cache / url.rsplit("/", 1)[-1]
    if target.exists() and hashlib.sha256(target.read_bytes()).hexdigest() == digest:
        return target
    print("Fetching", url, flush=True)
    with tempfile.TemporaryDirectory(dir=cache) as tmp:
        partial = Path(tmp) / target.name
        urllib.request.urlretrieve(url, partial)
        if hashlib.sha256(partial.read_bytes()).hexdigest() != digest:
            raise ValueError(f"Unexpected SHA-256 for {target.name}")
        partial.replace(target)
    return target


def prepare(platform, out, cache):
    cache.mkdir(parents=True, exist_ok=True)
    include = out / "voice/include/sherpa-onnx/c-api"
    lib = out / "voice/lib"
    model = out / "data/models/zipformer"
    for directory in (lib, include, model):
        directory.mkdir(parents=True, exist_ok=True)
    version, header_digest, suffix, digest = RUNTIMES[platform]
    header_cache = cache / version
    header_cache.mkdir(exist_ok=True)
    header = fetch(header_cache, f"https://raw.githubusercontent.com/k2-fsa/sherpa-onnx/{version}/sherpa-onnx/c-api/c-api.h",
                   header_digest)
    shutil.copyfile(header, include / "c-api.h")
    runtime = f"sherpa-onnx-{version}-{suffix}"
    archive = fetch(cache, f"{RELEASES}{version}/{runtime}.tar.bz2", digest)
    if platform == "android":
        prefix = "./jniLibs/arm64-v8a/"
        files = ["libsherpa-onnx-c-api.so", "libonnxruntime.so"]
    else:
        prefix = runtime + "/lib/"
        files = ["sherpa-onnx-c-api.lib", "sherpa-onnx-c-api.dll", "onnxruntime.dll"]
    with tarfile.open(archive) as package:
        for name in files:
            ((out if name.endswith(".dll") else lib) / name).write_bytes(package.extractfile(prefix + name).read())

    archive = fetch(cache, f"{RELEASES}kws-models/{MODEL}.tar.bz2",
                    "68447f4fbc67e70eee3a93961f36e81e98f47aef73ce7e7ca00885c6cd3616a6")
    with tarfile.open(archive) as package:
        files = {"tokens.txt": "tokens.txt", "english.phone": "en.phone"}
        for part in ("encoder", "decoder", "joiner"):
            precision = "" if part == "decoder" else ".int8"
            files[part + ".onnx"] = f"{part}-epoch-13-avg-2-chunk-16-left-64{precision}.onnx"
        for dest, source in files.items():
            (model / dest).write_bytes(package.extractfile(MODEL + "/" + source).read())
    for source in (ROOT / "src/vru/zipformer/english").glob("*.phone"):
        shutil.copyfile(source, model / source.name)
    # All keywords come from the current stream's slot list.
    (model / "empty.txt").write_bytes(b"")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("platform", choices=RUNTIMES)
    parser.add_argument("out", type=Path)
    parser.add_argument("--cache", type=Path, default=ROOT / "build/voice-cache")
    args = parser.parse_args()
    prepare(args.platform, args.out, args.cache)
