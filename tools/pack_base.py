"""Create a private baseline from the operator's local 1.21.11 visual assets."""
import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import zipfile

from controller.pack_bank import VERSION, write_json
from tools import asset_cache, item_cache, pack_compile


def build(root, jar, reports, items=None):
    """Publish only after both the visual archive and fallback bank are ready."""
    with asset_cache.new_directory(root) as stage:
        base, bank = stage/"BASE1", stage/"BANK1"
        for path in (base, bank, *(bank/n for n in ("base", "queue", "errors", "running", "refs"))):
            path.mkdir(mode=0o700)
        for name, limit in (("blocks.json", 32 << 20), ("registries.json", 2 << 20)):
            src = reports/name
            if not 0 < src.stat().st_size <= limit:
                raise ValueError("unexpected registry size")
            data = json.loads(src.read_bytes())
            if not isinstance(data, dict) or not data:
                raise ValueError("empty registry")
            write_json(base/name, data)
        names = item_cache._registry(items or base/"registries.json")
        write_json(base/"items.json", [dict(name=k, id=v) for k, v in names.items()])
        with closing(asset_cache.Assets(jar)) as source:
            # No classes, audio, scripts or arbitrary paths enter the converter.
            with zipfile.ZipFile(base/"vanilla.zip", "x", zipfile.ZIP_DEFLATED) as out:
                for path in sorted(source.members):
                    out.writestr(path, source.read(path))
            count = len(source.members)
        budget = pack_compile.Budget()
        with closing(pack_compile.Archive(base/"vanilla.zip", budget)) as assets:
            result = {}
            pack_compile._compile([(assets, False)], base, bank/"base", result, baseline=True)
            if budget.error:
                raise pack_compile.Rejected(budget.error)
        files = sorted(p.name for p in (bank/"base").iterdir())
        if "icons.ai1" not in files or set(files) - set(pack_compile.OUTPUTS):
            raise ValueError("invalid baseline")
        for name in files:
            (bank/"base"/name).chmod(0o600)
        write_json(bank/"base"/"ready.json", dict(version=VERSION, key="base", files=files))
    return dict(assets=count, materials=files)


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="New private cache directory")
    parser.add_argument("--jar", type=Path, required=True, help="Local Java 1.21.11 client JAR")
    parser.add_argument("--reports", type=Path, required=True, help="blocks.json and registries.json directory")
    parser.add_argument("--items", type=Path, help="Optional 1.21.11 items.json instead of the item registry")
    print(json.dumps(build(**vars(parser.parse_args()))))


if __name__ == "__main__":
    main()
