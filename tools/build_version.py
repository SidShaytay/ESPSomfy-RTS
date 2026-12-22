"""The version a firmware build reports."""
import os
import re
import subprocess

DEV_SUFFIX = re.compile(r'\+[0-9a-f]{7}(\.dirty)?')


def git(source, *args):
    return subprocess.check_output(['git', '-C', str(source), *args], text=True,
                                   stderr=subprocess.DEVNULL).strip()


def build_version(source, version):
    """version for a release, version+commit for any other build.

    The + part is semver build metadata: it names the build and doesn't change
    how versions compare.
    """
    # The release workflow builds the tag, after writing the version if needed.
    if os.environ.get('GITHUB_EVENT_NAME') == 'release':
        return version
    try:
        commit = git(source, 'rev-parse', 'HEAD')[:7]
        dirty = bool(git(source, 'status', '--porcelain', '--untracked-files=normal'))
        tags = git(source, 'tag', '--points-at', 'HEAD').splitlines()
    except (OSError, subprocess.CalledProcessError):
        # A source archive without git has no commit to name.
        return version
    if 'v' + version in tags and not dirty:
        return version
    return version + '+' + commit + ('.dirty' if dirty else '')


def is_build_of(reported, version):
    """Whether reported is version itself or a development build of it."""
    return reported == version or (
        reported.startswith(version) and bool(DEV_SUFFIX.fullmatch(reported[len(version):])))
