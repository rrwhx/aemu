"""Download and verify optional GPU test fixtures before reading them."""
import hashlib
from pathlib import Path
import subprocess


def fetch(directory, base, name, digest):
    path = directory / name
    source = path if path.exists() else path.with_suffix(".part")
    if source != path:
        subprocess.run(["curl", "-fLsS", "--retry", "3", base + name, "-o", source], check=True)
    if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
        raise ValueError(f"Checksum mismatch for {name}")
    if source != path:
        source.replace(path)
    return path


def fetch_image(directory):
    """Use the same pinned photograph for classifiers and image prompts."""
    return fetch(directory, "https://raw.githubusercontent.com/pytorch/hub/"
                  "c3beaae7d32fca2a23fec30aa7938ef5c9b6e5d5/images/", "dog.jpg",
                  "f3f87bb8ab3c26c7ecfd3ac60421d7f32b0503d1d6c5baf8bac42ed93d86351a")


if __name__ == "__main__":
    import argparse

    parser = argparse.ArgumentParser(description="Fetch the shared vision test image")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    fetch_image(args.directory)
