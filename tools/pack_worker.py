#!/usr/bin/env python3
"""Drain one private visual queue. No server connection, archive extraction or account credentials."""
import argparse
from contextlib import ExitStack
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

if __name__ == "__main__":
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from controller.pack_bank import (FILES, JOB_SECONDS, KEY, VERSION, available, checked, key_for,
                                  ordered, private_dir, read_json, ready, write_json)


class Rejected(Exception):
    pass


def inputs(root, layers):
    result = []
    for digest in layers:
        path = root/(digest+".pack")
        # The native cache publishes immutable, single-link files. Verify
        # them again in the isolated worker before handing anything to ZIP.
        h = hashlib.sha1()
        with checked(path,128<<20) as stream:
            for data in iter(lambda:stream.read(64<<10), b""):
                h.update(data)
            if hasattr(os,"posix_fadvise"):
                try:
                    os.posix_fadvise(stream.fileno(),0,0,os.POSIX_FADV_DONTNEED)
                except OSError:
                    pass
        if h.hexdigest() != digest:
            raise Rejected("digest_mismatch")
        result.append(path)
    return result


def conversion(root, stage, paths):
    command = [sys.executable, "-IB", str(Path(__file__).with_name("pack_compile.py")),
               "--base",str(root/"BASE1"), "--output",str(stage)]
    for path in paths:
        command += ["--pack",str(path)]
    env = {"PATH":"/usr/bin:/bin","LC_ALL":"C","PYTHONUTF8":"1","PYTHONNOUSERSITE":"1",
           "TMPDIR":str(stage),"MALLOC_ARENA_MAX":"1"}
    run = subprocess.run(command, env=env, stdin=subprocess.DEVNULL, capture_output=True,
                         timeout=JOB_SECONDS-150)
    if run.returncode:
        try:
            reason = json.loads(run.stderr)["error"]
        except (ValueError, TypeError, KeyError):
            reason = "compiler_exit"
        if not isinstance(reason,str) or not re.fullmatch("[a-z0-9_]{1,64}",reason):
            reason = "compiler_exit"
        raise Rejected(reason)
    summary = json.loads(run.stdout)
    files = summary["files"]
    if (not set(files).issubset(FILES) or sorted(files)!=sorted(p.name for p in stage.iterdir())):
        raise Rejected("unexpected_output")
    for name in files:
        with checked(stage/name,96<<20):
            pass
    return summary


def font_bank(stage, paths):
    from controller.hud_glyphs import MAX_CACHE, compile_layers
    try:
        with ExitStack() as stack:
            result = compile_layers([stack.enter_context(checked(p,128<<20)) for p in paths])
            if len(json.dumps(result,ensure_ascii=False,separators=(",",":")).encode())>MAX_CACHE:
                return None
            write_json(stage/"glyphs.json",result)
            return sum(len(items) for items in result["fonts"].values())
    except Exception:
        # A nonstandard font cannot invalidate a successfully baked block bank.
        return None


def build(root, layers):
    bank = root/"BANK1"
    key = key_for(layers)
    marker = ready(bank,key)
    if marker:
        return marker
    started = time.monotonic()
    paths = inputs(root,layers)
    if shutil.disk_usage(bank).free < 384<<20:
        raise Rejected("disk_space")
    stage = Path(tempfile.mkdtemp(dir=bank,prefix=".build-"))
    try:
        result = conversion(root,stage,paths)
        glyphs = font_bank(stage,paths)
        items = result.get("items",{})
        marker = dict(version=VERSION,key=key,files=result["files"],layers=len(layers),
                      reduced=result.get("reduced",0),skipped=result.get("skipped",0),
                      partial=bool(result.get("skipped")) or glyphs is None or not (result["files"] or glyphs),
                      seconds=round(time.monotonic()-started,2),peak_kib=result["peak_rss_kib"],
                      glyphs=glyphs,icons=items.get("records",0),sprites=items.get("server_sprites",0),
                      models=items.get("visible_models",0),objects=result.get("objects",{}).get("meshes",0),
                      states=result.get("blocks",{}).get("server_states",0),
                      textures=result.get("blocks",{}).get("server_textures",0))
        write_json(stage/"ready.json",marker)
        # Do not expose half a family to a viewer. Readers keep open mappings
        # for an old bank until they reach a synchronous frame boundary.
        os.rename(stage,bank/key)
        return marker
    finally:
        if stage.exists():
            shutil.rmtree(stage,ignore_errors=True)


def job_layers(path):
    value = read_json(path).get("layers")
    if not isinstance(value,list) or not value or not all(isinstance(p,str) for p in value):
        raise Rejected("bad_job")
    layers = ordered(" ".join(value))
    if list(layers)!=value or key_for(layers)!=path.stem:
        raise Rejected("bad_job")
    return layers


def cleanup(bank):
    # Only clean up work created by this converter, never private routes,
    # credentials or files outside BANK1. Protect all active prefixes.
    keep = set()
    for ref in (bank/"refs").glob("*.json"):
        try:
            layers = ordered(" ".join(read_json(ref).get("layers",[])))
        except (TypeError,ValueError):
            continue
        keep.update(key_for(layers[:i]) for i in range(1,len(layers)+1))
    old = []
    for path in bank.iterdir():
        if not private_dir(path):
            continue
        if re.fullmatch(r"\.build-[a-z0-9_]{8}",path.name):
            shutil.rmtree(path,ignore_errors=True)
        elif KEY.fullmatch(path.name) and path.name not in keep and ready(bank,path.name):
            old.append((path.stat().st_mtime,path))
    for stamp,path in sorted(old,reverse=True)[4:]:
        if time.time()-stamp>3600:
            shutil.rmtree(path,ignore_errors=True)
    for path in (bank/"errors").glob("*.json"):
        if KEY.fullmatch(path.stem) and path.stem not in keep and time.time()-path.lstat().st_mtime>86400:
            path.unlink(missing_ok=True)


def drain(root, *, one=False):
    bank = root/"BANK1"
    if (not root.is_absolute() or not all(private_dir(p) for p in
            (root,root/"BASE1",bank,bank/"queue",bank/"running",bank/"refs",bank/"errors"))
            or not ready(bank,"base")):
        raise Rejected("private_base_required")
    fd = os.open(bank,os.O_RDONLY | os.O_NOFOLLOW | os.O_DIRECTORY)
    try:
        try:
            fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
        except BlockingIOError:
            return
        cleanup(bank)
        for path in (bank/"running").glob("*.job"):
            # Left by an interrupted, timed-out or memory-reclaimed worker.
            if KEY.fullmatch(path.stem):
                path.unlink(missing_ok=True)
        for job in sorted((bank/"queue").glob("*.job")):
            if not KEY.fullmatch(job.stem):
                continue
            path = bank/"running"/job.name
            error = bank/"errors"/(job.stem+".json")
            job.replace(path)
            try:
                if not available():
                    continue  # the supervisor retries on recovery
                layers = job_layers(path)
                # rename preserves the enqueue time. A second stack may have
                # waited for the full lifetime of the preceding activation.
                os.utime(path, follow_symlinks=False)
                build(root,layers)
                error.unlink(missing_ok=True)
            except (OSError,ValueError,Rejected,subprocess.TimeoutExpired,KeyError,MemoryError) as exc:
                reason = str(exc) if isinstance(exc,Rejected) else "conversion_failed"
                if available():
                    write_json(error,dict(version=VERSION,reason=reason))
            finally:
                path.unlink(missing_ok=True)
            if one:
                # The launcher checks for more work on its next tick.
                return
    finally:
        os.close(fd)


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root",type=Path,required=True)
    try:
        drain(parser.parse_args().root,one=True)
    except Exception:
        print("material queue unavailable",file=sys.stderr)
        sys.exit(1)
