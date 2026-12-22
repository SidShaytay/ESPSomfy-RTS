"""The reported version, against a real throwaway git repository."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
from build_version import build_version, is_build_of


class BuildVersionTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.source = Path(directory.name)
        # CI sets this for the whole job; each test decides for itself.
        environment = patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        os.environ.pop('GITHUB_EVENT_NAME', None)

    def git(self, *args):
        return subprocess.check_output(['git', '-C', str(self.source), '-c', 'user.name=t', '-c', 'user.email=t@example.invalid',
                                        '-c', 'commit.gpgsign=false', '-c', 'tag.gpgsign=false', *args], text=True).strip()

    def commit(self):
        self.git('init', '-q')
        (self.source / 'file').write_text('one')
        self.git('add', 'file')
        self.git('commit', '-qm', 'one')
        return self.git('rev-parse', 'HEAD')[:7]

    def test_untagged_build_names_its_commit(self):
        commit = self.commit()
        self.assertEqual(build_version(self.source, '4.3.1'), '4.3.1+' + commit)

    def test_uncommitted_changes_show(self):
        commit = self.commit()
        self.git('tag', 'v4.3.1')
        (self.source / 'file').write_text('two')
        self.assertEqual(build_version(self.source, '4.3.1'), '4.3.1+' + commit + '.dirty')

    def test_tagged_release_is_plain(self):
        self.commit()
        self.git('tag', 'v4.3.1')
        self.assertEqual(build_version(self.source, '4.3.1'), '4.3.1')

    def test_another_versions_tag_does_not_count(self):
        commit = self.commit()
        self.git('tag', 'v4.3.0')
        self.assertEqual(build_version(self.source, '4.3.1'), '4.3.1+' + commit)

    def test_release_workflow_is_plain_even_after_writing_the_version(self):
        self.commit()
        (self.source / 'file').write_text('two')
        with patch.dict(os.environ, GITHUB_EVENT_NAME='release'):
            self.assertEqual(build_version(self.source, '4.4.0'), '4.4.0')

    def test_source_without_git_is_plain(self):
        self.assertEqual(build_version(self.source, '4.3.1'), '4.3.1')

    def test_only_a_commit_may_follow_the_version(self):
        for reported in ('4.3.1', '4.3.1+25311cf', '4.3.1+25311cf.dirty'):
            self.assertTrue(is_build_of(reported, '4.3.1'), reported)
        for reported in ('4.3.10', '4.3.2+25311cf', '4.3.1+', '4.3.1+25311cf.other', '4.3.1-rc1'):
            self.assertFalse(is_build_of(reported, '4.3.1'), reported)


if __name__ == '__main__':
    unittest.main()
