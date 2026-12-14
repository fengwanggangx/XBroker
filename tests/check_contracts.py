"""Compare all four wire contracts, optionally verifying fresh C++ generation."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PROJECTS = ("XEngine", "XTrader", "XBroker", "HQMarket")
STEMS = ("request", "ai", "v1/market")


def compare(reference, target, suffixes):
    errors = []
    for stem in STEMS:
        for suffix in suffixes:
            name = stem + suffix
            try:
                # Windows checkouts may use CRLF even for identical Git blobs.
                if ((reference / name).read_bytes().replace(b"\r\n", b"\n") !=
                        (target / name).read_bytes().replace(b"\r\n", b"\n")):
                    errors.append(f"Wire contract differs: {reference / name} <> {target / name}")
            except OSError as exc:
                errors.append(str(exc))
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify-generated", action="store_true", help="Requires protoc 29.3")
    args = parser.parse_args()
    reference, *others = [ROOT / p / p / "request" for p in PROJECTS]
    generated = (".pb.h", ".pb.cc")
    errors = []
    for target in others:
        errors.extend(compare(reference, target, (".proto", *generated)))
    if args.verify_generated:
        protoc = os.environ.get("PROTOC", "protoc")
        version = subprocess.check_output([protoc, "--version"], text=True).strip()
        if version != "libprotoc 29.3":
            parser.error(f"Expected libprotoc 29.3, got {version}")
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([protoc, "-I.", "--cpp_out=" + tmp,
                            *(s + ".proto" for s in STEMS)], cwd=reference, check=True)
            errors.extend(compare(reference, Path(tmp), generated))
    if errors:
        raise SystemExit("\n".join(errors))
    print("Four projects match (3 schemas and 6 C++ files per project)")


if __name__ == "__main__":
    main()
