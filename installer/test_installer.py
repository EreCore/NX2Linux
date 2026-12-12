# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline installer regression checks. Run with python3 -B test_installer.py."""
import base64, hashlib, json, os, tempfile, unittest
from pathlib import Path
from unittest.mock import patch, MagicMock
import fetch, install

class Checks(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root=Path(tmp.name)
        self.dest=self.root/'target'
        self.dest.mkdir()
        self.tree=self.root/'payload'
        self.tree.mkdir()
        (self.tree/'file').write_bytes(b'test')

    def test_hash_rejection_and_resume(self):
        path=self.root/'archive'
        path.write_bytes(b'wrong')
        wanted=hashlib.sha256(b'correct').hexdigest()
        conn=MagicMock()
        response=conn.getresponse.return_value.__enter__.return_value
        response.status=200
        response.read.side_effect=[b'bad',b'',b'correct',b'']
        with patch.object(fetch.local,'connection',conn,create=True):
            with self.assertRaisesRegex(ValueError,'SHA-256'):
                fetch.download(path,'core/abc',wanted)
            self.assertEqual(path.read_bytes(),b'wrong')
            fetch.download(path,'core/abc',wanted)
            fetch.download(path,'core/abc',wanted)
            self.assertEqual(conn.request.call_count,2)
            self.assertEqual(path.read_bytes(),b'correct')

    def test_redirect_refused(self):
        conn=MagicMock()
        response=conn.getresponse.return_value.__enter__.return_value
        response.status=302
        with patch.object(fetch.local,'connection',None,create=True), patch.object(fetch.http.client,'HTTPSConnection',return_value=conn), patch.object(fetch.time,'sleep'):
            with self.assertRaisesRegex(OSError,'302'):
                fetch.download(self.root/'a','core/a')
        self.assertFalse((self.root/'a').exists())

    def test_manifest(self):
        plan=install.read_plan()
        self.assertIn('plasma-workspace',plan)
        self.assertEqual(len(plan),650)
        self.assertEqual(install.LANGS[0],'en_US')
        for row in plan.values():
            self.assertTrue(base64.b64decode(row[-1],validate=True))
        plan['bash'][0]='wrong'
        with patch.object(json,'loads',return_value=plan):
            with self.assertRaisesRegex(ValueError,'Inconsistent'):
                install.read_plan()

    def test_readback_mismatch(self):
        with patch.object(install,'digest',side_effect=['a','b']):
            with self.assertRaisesRegex(ValueError,'Read-back'):
                install.publish(self.tree,self.dest)
        self.assertEqual(list((self.dest/'switch').iterdir()),[])

    def test_preserve(self):
        out=install.publish(self.tree,self.dest)
        (out/'file').write_bytes(b'personal')
        with self.assertRaisesRegex(ValueError,'already exists'):
            install.publish(self.tree,self.dest)
        self.assertEqual((out/'file').read_bytes(),b'personal')

    def test_link(self):
        (self.dest/'switch').symlink_to(self.tree)
        with self.assertRaisesRegex(ValueError,'symbolic'):
            install.publish(self.tree,self.dest)

if __name__=='__main__':
    unittest.main(verbosity=2)
