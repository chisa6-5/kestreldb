"""Bundle the local WebAssembly build and UI into one offline HTML file."""
from pathlib import Path
import argparse
import re


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("module", type=Path, help="CMake output kestrel-lab.js")
    parser.add_argument("out", type=Path, help="Output HTML")
    args = parser.parse_args()
    here = Path(__file__).parent
    page = (here / "index.html").read_text(encoding="utf-8")
    for marker, path in [
        ("<!-- MARK -->", here / "mark.svg"),
        ("/* LAB_CSS */", here / "lab.css"),
        ("/* LAB_JS */", here / "lab.js"),
        ("/* KESTREL_WASM */", args.module),
    ]:
        content = path.read_text(encoding="utf-8")
        if path.suffix == ".js":
            content = re.sub("</script", r"<\\/script", content, flags=re.IGNORECASE)
        if page.count(marker) != 1:
            raise ValueError(f"Expected exactly one {marker} in template")
        page = page.replace(marker, content)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(page.encode("utf-8"))
    print(f"{args.out.name}  {args.out.stat().st_size:,} bytes")


if __name__ == "__main__":
    main()
