"""Private synthetic cache, low priority worker and native socket tests."""
import hashlib
import json
import os
from pathlib import Path
import tempfile
import time
import unittest
from unittest.mock import patch

from controller import pack_bank as banks
from tools import pack_worker
from test_pack_compile import archive, BASE, SPRITE, MODEL, MENU, leaf, png, RED, BLUE, GREEN, registry
from test_pack_fonts import DEFAULT, A, space, metric


def base(root):
    bank = root/"BANK1"
    for path in (root/"BASE1",bank,*(bank/n for n in ("base","queue","running","refs","errors"))):
        path.mkdir(mode=0o700)
    banks.write_json(bank/"base"/"ready.json",dict(version=banks.VERSION,key="base"))
    return bank


def mark(bank, *parts):
    key = banks.key_for(parts)
    (bank/key).mkdir(mode=0o700)
    banks.write_json(bank/key/"ready.json",dict(version=banks.VERSION,key=key))
    return key


class Banks(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.bank = base(self.root)
        # Exercise both budget transitions even on a host already under
        # pressure. Do not depend on, or write to, its actual cgroup.
        self.limit = self.root/"memory.max"
        self.limit.write_text(str(125<<20))
        simulated = patch.object(banks,"BULK",self.limit)
        simulated.start()
        self.addCleanup(simulated.stop)
        self.one, self.two = (banks.VisualBank(n,self.root) for n in ("first","second"))
        self.a,self.b,self.c = "a"*40,"b"*40,"c"*40

    def jobs(self):
        return list((self.bank/"queue").glob("*.job"))

    def test_order_replacement_pop_and_no_cross_account(self):
        a,b,c = self.a,self.b,self.c
        self.assertEqual(banks.ordered(" ".join((a,b,a))),(b,a))
        self.assertNotEqual(banks.key_for((a,b)),banks.key_for((b,a)))
        first = mark(self.bank,a)
        self.one.update(a)
        self.two.update(a)
        self.assertEqual(self.two.frame(),b"B"+bytes.fromhex(first))
        self.one.update(a+" "+b)
        self.assertEqual(len(self.jobs()),1)
        self.assertEqual(self.one.snapshot(),dict(layers=2,active=1,state="pending",revision=1))
        self.assertEqual(self.one.frame(),b"B"+bytes.fromhex(first))
        self.assertEqual(self.one.frame(),b"")
        self.assertNotIn(first,str(self.one.snapshot()))
        self.assertNotIn(a,str(self.one.snapshot()))
        # A cache completion for a world we left is never activated.
        self.one.update(c)
        self.assertEqual(self.one.frame(),b"B"+bytes(32))
        ab = mark(self.bank,a,b)
        self.one.refresh(True)
        self.assertEqual(self.one.key,"base")
        self.one.update(a+" "+b)
        self.assertEqual(self.one.frame(),b"B"+bytes.fromhex(ab))
        self.one.rendered(first,0)
        self.assertIsNone(self.one.verified)
        self.one.rendered(ab,1)
        self.assertEqual(self.one.snapshot()["state"],"partial")
        self.one.rendered(ab,0)
        self.assertTrue(self.one.snapshot()["verified"])
        self.assertEqual(self.one.snapshot()["state"],"ready")
        self.assertEqual(self.two.frame(),b"")
        self.one.update(a)
        self.assertEqual(self.one.key,first)
        self.one.update("")
        self.assertEqual(self.one.frame(),b"B"+bytes(32))
        self.assertEqual(self.two.key,first)
        self.assertEqual(self.one.snapshot()["state"],"base")

    def test_model_counts_only_describe_the_selected_bank(self):
        key=mark(self.bank,self.a)
        path=self.bank/key/"ready.json"
        meta=dict(version=banks.VERSION,key=key,reduced=24,skipped=1,partial=True)
        banks.write_json(path,meta)
        self.one.update(self.a)
        self.assertEqual(self.one.snapshot()['state'],'partial')
        self.assertEqual(self.one.snapshot()['reduced'],24)
        self.assertEqual(self.one.snapshot()['skipped'],1)
        self.assertNotIn('reduced',self.two.snapshot())
        self.one.update(self.a+' '+self.b)
        self.assertEqual(self.one.snapshot()['reduced'],24)
        banks.write_json(path,dict(meta,reduced='private',skipped=True))
        self.one.refresh(True)
        self.assertNotIn('reduced',self.one.snapshot())
        self.assertNotIn('skipped',self.one.snapshot())
        self.one.reset()
        self.assertNotIn('skipped',self.one.snapshot())

    def test_budget_and_invalid_input(self):
        bad = ("../", self.a+"  "+self.b,self.a.upper(), "/" + self.a, ["a"], " ".join([self.a]*9))
        for invalid in bad:
            self.one.update(invalid)
        self.assertFalse(self.jobs())
        self.limit.write_text(str(4<<20))
        self.one.update(self.a)
        self.assertEqual(self.one.state,"deferred")
        self.assertFalse(self.jobs())
        self.limit.write_text(str(125<<20))
        self.one.refresh(True)
        self.two.update(self.a)
        self.assertEqual(len(self.jobs()),1)
        self.limit.write_text(str(4<<20))
        pack_worker.drain(self.root)
        self.assertFalse(self.jobs())
        self.assertFalse(list((self.bank/"errors").glob("*.json")))
        self.two.refresh(True)
        self.assertEqual(self.two.state,"deferred")
        self.limit.write_text("max")
        self.two.next_request=0
        self.two.refresh(True)
        self.assertEqual(len(self.jobs()),1)
        self.one.status("loading")
        self.assertEqual(self.one.snapshot()["state"],"downloading")
        self.one.status("declined unsupported")
        self.assertEqual(self.one.snapshot()["state"],"unsupported")
        self.one.status("download-http-403")
        self.assertEqual(self.one.snapshot()["state"],"failed")
        self.one.reset()
        self.assertEqual(self.one.snapshot()["state"],"base")
        self.bank.chmod(0o755)
        self.assertFalse(banks.VisualBank("other",self.root).enabled)

    def test_slow_shared_worker_has_a_fresh_budget_per_stack(self):
        self.one.update(self.a)
        self.two.update(self.b)
        self.assertEqual(len(self.jobs()),2)
        then = time.time() - banks.JOB_SECONDS - 10
        for path in (self.bank/"queue").glob("*.job"):
            os.utime(path,(then,then))
        seen = []
        def delayed(root,layers):
            running = self.bank/"running"/(banks.key_for(layers)+".job")
            self.assertLess(time.time()-running.stat().st_mtime,5)
            started = time.time()-700
            os.utime(running,(started,started))
            count = len(self.jobs())
            for acc in (self.one,self.two):
                acc.next_request=0
                acc.refresh(True)
            self.assertEqual(len(self.jobs()),count)
            mark(self.bank,*layers)
            seen.append(layers)
        with patch.object(pack_worker,"build",side_effect=delayed):
            pack_worker.drain(self.root,one=True)
            self.assertEqual((len(seen),len(self.jobs())),(1,1))
            pack_worker.drain(self.root,one=True)
            self.assertEqual((len(seen),len(self.jobs())),(2,0))
        self.assertEqual(set(seen),{(self.a,),(self.b,)})
        self.assertEqual(banks.JOB_SECONDS,1200)

    def test_repaired_failed_bank_can_refresh_without_a_new_lease(self):
        self.one.update(self.a)
        pack_worker.drain(self.root)
        self.one.refresh(True)
        self.assertEqual(self.one.state,'failed')
        mark(self.bank,self.a)
        self.one.next_check=0
        self.one.refresh()
        self.assertEqual(self.one.state,'ready')
        self.assertFalse(self.jobs())

    def test_untrusted_and_incomplete_inputs(self):
        (self.root/(self.a+".pack")).symlink_to(self.bank/"base"/"ready.json")
        self.one.update(self.a)
        pack_worker.drain(self.root)
        self.one.refresh(True)
        self.assertEqual(self.one.state,"failed")
        self.assertEqual(self.one.key,"base")
        self.assertFalse(self.jobs())
        path = self.root/(self.b+".pack")
        path.write_bytes(b"wrong digest")
        path.chmod(0o400)
        self.one.update(self.b)
        pack_worker.drain(self.root)
        self.one.refresh(True)
        self.assertEqual(self.one.state,"failed")
        self.assertFalse(list(self.bank.glob(".build-*")))
        self.assertFalse((self.bank/banks.key_for((self.b,))).exists())
        self.assertFalse(self.jobs())
        self.assertEqual(self.one.fonts("../../unsafe"),{})
        self.assertEqual(self.one.fonts("z"*64),{})

    def test_visual_and_glyph_bank_are_atomic_and_reused(self):
        vanilla = self.root/"BASE1"
        for name,data in (("items",registry()),("blocks",{}),("registries",{})):
            (vanilla/(name+".json")).write_text(json.dumps(data))
        archive(vanilla/"vanilla.zip", {
            BASE+"items/compass.json":{"model":leaf("demo:item/base")},
            "assets/demo/models/item/base.json":{"textures":{"layer0":"demo:item/base"}},
            "assets/demo/textures/item/base.png":png(16,16,RED)})
        layers=[]
        for entries in (
            {SPRITE:png(16,16,BLUE),MODEL:{"textures":{"layer0":"demo:item/swatch"}},
             MENU:{"model":leaf("demo:item/swatch")},DEFAULT:{"providers":[space(**{A:11})]}},
            {SPRITE:png(16,16,GREEN),DEFAULT:{"providers":[space(**{A:17})]}}
        ):
            src=archive(self.root/"data",entries)
            digest=hashlib.sha1(src.read_bytes()).hexdigest()
            src.chmod(0o400)
            src.rename(self.root/(digest+".pack"))
            layers.append(digest)
        self.one.update(layers[0])
        self.two.update(" ".join(layers))
        self.assertEqual(len(self.jobs()),2)
        pack_worker.drain(self.root)
        for acc,advance in ((self.one,11),(self.two,17)):
            acc.refresh(True)
            self.assertEqual(acc.state,"ready")
            self.assertEqual(metric(acc.fonts(acc.key),A),[advance])
            self.assertTrue((self.bank/acc.key/"icons.hd1").is_file())
        self.assertNotEqual((self.bank/self.one.key/"icons.ai1").read_bytes(),
                            (self.bank/self.two.key/"icons.ai1").read_bytes())
        self.one.update(" ".join(layers))
        self.assertEqual(self.one.key,self.two.key)
        self.assertFalse(self.jobs())
        self.assertFalse(list((self.bank/"running").glob("*.job")))
        self.assertFalse(list(self.bank.glob(".build-*")))
