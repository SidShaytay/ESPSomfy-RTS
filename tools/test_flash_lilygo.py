import contextlib
import copy
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch
import zlib

sys.path.insert(0, str(Path(__file__).parent))
import flash_lilygo as flash  # noqa: E402

ELF_FILE = b'new elf'
NEW, OLD = hashlib.sha256(ELF_FILE).hexdigest(), hashlib.sha256(b'old elf').hexdigest()


def crc(data):
    return zlib.crc32(data, 0xffffffff)


def image(elf, extra=b''):
    body = bytearray(400)
    body[176 - 32:208 - 32] = bytes.fromhex(elf)
    body += extra
    body += b'\0' * (-len(body) % 4)
    head = bytearray(24)
    head[0], head[1], head[12], head[23] = 0xe9, 1, 9, 1
    data = bytes(head) + struct.pack('<II', 0x3c000000, len(body)) + bytes(body)
    checksum = 0xef
    for byte in body:
        checksum ^= byte
    data += b'\0' * (15 - len(data) % 16) + bytes([checksum])
    return data + hashlib.sha256(data).digest()


def nvs(counters):
    """One page: a ShadeCodes namespace, a string that must be skipped, and the counters."""
    def entry(namespace, kind, span, key, value):
        head, tail = bytes([namespace, kind, span, 0xff]), key.encode().ljust(16, b'\0') + value.ljust(8, b'\xff')
        return head + struct.pack('<I', crc(head + tail)) + tail
    secret = b'hidden\0'
    rows = [entry(0, 1, 1, 'ShadeCodes', b'\1'), entry(0, 1, 1, 'WIFI', b'\2'),
            entry(2, 0x21, 2, 'passphrase', struct.pack('<HHI', len(secret), 0xffff, crc(secret))), secret.ljust(32, b'\xff')]
    rows += [entry(1, 2, 1, f'_{address}', struct.pack('<H', code)) for address, code in counters.items()]
    bitmap = bytearray(b'\xff' * 32)
    for index in range(len(rows)):
        bitmap[index // 4] &= ~(1 << (index % 4 * 2))
    head = struct.pack('<IIB19s', 0xfffffffe, 0, 0xfe, b'\xff' * 19)
    page = head + struct.pack('<I', crc(head[4:])) + bytes(bitmap) + b''.join(rows)
    return page.ljust(4096, b'\xff') + b'\xff' * 0x4000


def partitions(layout=flash.LAYOUT):
    table = b''.join(struct.pack('<HBBII16sI', 0x50aa, 0, 0, *where, name.encode(), 0) for name, where in layout.items())
    return table + b'\xeb\xeb' + b'\xff' * 14 + hashlib.md5(table).digest()


def ota(sequence, state=2):
    number = struct.pack('<I', sequence)
    return number + b'\xff' * 20 + struct.pack('<II', state, crc(number))


COUNTERS = {1001: 41, 1002: 7, 5005: 300}


def whole_flash(state=2, counters=COUNTERS):
    raw = bytearray(b'\xff' * flash.FLASH_BYTES)
    for offset, data in ((0, b'bootloader'), (0x8000, partitions()), (0x9000, nvs(counters)), (0xe000, ota(4)), (0xf000, ota(5, state)),
                         (0x10000, image(OLD)), (0x340000, image(NEW))):
        raw[offset:offset + len(data)] = data
    return bytes(raw)


def controller_state():
    return {'header': {'serverId': 'AABBCC'}, 'status': {}, 'rooms': [{'roomId': 1, 'name': 'Private room'}],
            'shades': [{'shadeId': 1, 'remoteAddress': 1001, 'lastRollingCode': 41, 'name': 'Private shade',
                        'linkedRemotes': [{'remoteAddress': 5005, 'lastRollingCode': 300}]}],
            'groups': [{'groupId': 1, 'remoteAddress': 1002, 'lastRollingCode': 7}],
            'settings': {'network': {'passphrase': 'hidden'}}, 'defaults': {'name': '', 'position': 0, 'passphrase': ''}}


def startup(slot, elf, healthy=True):
    text = f'ESP-ROM:esp32s3-20210327\r\nrst:0xc (RTC_SW_CPU_RST),boot:0x8\r\nLCD running slot={slot} elfSHA256={elf}\r\n'
    return (text + ('OTA health confirmed=1\r\n' if healthy else '')).encode()


class FakeBoard:
    def __init__(self, raw):
        self.raw, self.data, self.starts, self.fail_read = raw, b'', 0, None

    def check_free(self):
        pass

    def read(self, server_id, size, output):
        assert server_id == 'AABBCC'
        if self.fail_read:
            raise self.fail_read
        output.write_bytes(self.raw[:size])

    def start(self):
        self.starts += 1
        self.data += startup('app0', OLD)

    def heard(self, since=0):
        return self.data[since:]

    def running(self):
        return flash.RUNNING.findall(self.data.decode())[-1]


class FakeController:
    """Installs what it is sent, unless told to behave otherwise."""
    def __init__(self, board):
        self.board, self.uploads, self.states, self.status = board, 0, [], None
        self.now, self.after, self.boots = controller_state(), None, startup('app1', NEW)

    def wait_until_idle(self, seconds, say=print):
        pass

    def get(self, path, limit=0, timeout=0):
        return b'x' * 200

    def state(self):
        if self.uploads and isinstance(self.after, Exception):
            raise self.after
        return copy.deepcopy(self.after if self.uploads and self.after else self.now)

    def upload(self, build):
        self.uploads += 1
        self.board.data += self.boots
        return '123'

    def progress(self, operation):
        return self.status


class FlashLilygo(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.folder = self.root / 'install'
        self.folder.mkdir()
        self.artifacts = self.root / 'artifacts'
        self.write_build()
        self.board = FakeBoard(whole_flash())
        self.controller = FakeController(self.board)
        self.said = []

    def write_build(self, dirty=False, extra=b'', elf=ELF_FILE):
        self.artifacts.mkdir(exist_ok=True)
        firmware = image(NEW, b'ID|v9\0OTA health confirmed=1\0' + extra)
        source = {'identity': {'marker': 'ID|v9', 'source_sha': 'c0ffee00' * 5, 'version': 'v9.0.0'}, 'source': {'dirty': dirty}}
        manifest = {'source': {'dirty': dirty, 'revision': 'c0ffee00' * 5},
                    'target': {'environment': 'lilygo-t-embed-cc1101', 'assets_mode': 'bundled'}}
        for name, data in {'firmware.bin': firmware, 'firmware.elf': elf, 'bootloader.bin': b'bootloader', 'partitions.bin': partitions(),
                           'update-source.json': json.dumps(source).encode(), 'flash-manifest.json': json.dumps(manifest).encode()}.items():
            (self.artifacts / name).write_bytes(data)

    def install(self, full=False):
        job = flash.Job(self.controller, self.board, self.folder, self.said.append)
        with patch('time.sleep'):
            job.install(flash.Build(self.artifacts), full, wait=0, watch=0)

    def refuses(self, message, kind=flash.Stopped, uploads=0, **options):
        with self.assertRaisesRegex(kind, message):
            self.install(**options)
        self.assertEqual(self.controller.uploads, uploads)
        self.assertFalse((self.root / 'LATEST_VERIFIED_DEPLOYMENT').exists())

    def test_quick_install_saves_only_settings_and_counters(self):
        self.install()
        self.assertEqual((self.controller.uploads, self.board.starts), (1, 1))
        self.assertEqual((self.folder / 'flash-first-64kb.bin').stat().st_size, 0x10000)
        result = json.loads((self.folder / 'result.json').read_text())
        self.assertEqual((result['backup'], result['slot'], result['counters_checked'], result['installed']), ('quick', 'app1', 3, True))
        self.assertEqual((self.root / 'LATEST_VERIFIED_DEPLOYMENT').read_text().strip(), str(self.folder))

    def test_full_install_saves_all_flash_and_the_previous_firmware(self):
        self.install(full=True)
        self.assertEqual((self.folder / 'flash-16mb.bin').stat().st_size, flash.FLASH_BYTES)
        self.assertEqual((self.folder / 'previous-firmware.bin').read_bytes(), image(OLD))

    def test_nothing_private_is_printed(self):
        self.controller.after = controller_state()
        self.controller.after['settings']['network']['passphrase'] = 'other'
        with self.assertRaises(flash.NeedsLook) as caught:
            self.install()
        self.assertIn('settings.network.passphrase', str(caught.exception))
        for secret in ('hidden', 'other', 'Private'):
            self.assertNotIn(secret, str(caught.exception) + ' '.join(self.said))

    def test_a_failed_read_still_restarts_the_controller(self):
        self.board.fail_read = flash.Stopped('Reading failed')
        self.refuses('Reading failed')
        self.assertEqual(self.board.starts, 1)

    def test_a_counter_that_differs_from_the_backup_stops_it(self):
        self.board.raw = whole_flash(counters={**COUNTERS, 5005: 299})
        self.refuses('1 of 3 rolling codes')

    def test_unconfirmed_firmware_stops_it(self):
        self.board.raw = whole_flash(state=1)
        self.refuses('not been confirmed')

    def test_a_different_bootloader_stops_it(self):
        self.board.raw = b'Bootloader' + self.board.raw[10:]
        self.refuses('bootloader differs')

    def test_a_refused_update_is_reported_at_once_as_unchanged(self):
        # An upload while a test build was busy ended this way, and took 5 minutes to say so.
        self.controller.boots = b''
        self.controller.status = {'state': 'error', 'error': 'Inactive firmware write failed', 'busy': False}
        self.refuses('Inactive firmware write failed.*previous firmware', uploads=1)

    def test_a_crash_after_the_upload_needs_a_look(self):
        self.controller.boots = startup('app1', NEW, healthy=False) + b'Guru Meditation Error\r\n'
        self.refuses('crash', flash.NeedsLook, uploads=1)

    def test_the_old_firmware_starting_again_needs_a_look(self):
        self.controller.boots = startup('app0', OLD)
        self.refuses('different firmware', flash.NeedsLook, uploads=1)

    def test_a_problem_after_the_install_is_never_called_unchanged(self):
        self.controller.after = flash.Stopped('A shutter is moving.')
        self.refuses('new firmware is running', flash.NeedsLook, uploads=1)

    def test_a_folder_is_used_for_one_upload_only(self):
        self.install()
        with self.assertRaises(FileExistsError):
            self.install()
        self.assertEqual(self.controller.uploads, 1)

    def test_builds_that_must_not_be_installed(self):
        for options, message in (({'dirty': True}, 'uncommitted'), ({'extra': b'STACK_AUDIT schema=1'}, 'stack measurement'),
                                 ({'elf': b'another'}, 'does not belong')):
            with self.subTest(message):
                self.write_build(**options)
                self.refuses(message)
        self.assertEqual(self.board.starts, 0)

    def test_damaged_images_and_tables(self):
        good = image(OLD)
        self.assertEqual(flash.image_bytes(good + b'\xff' * 64), len(good))
        for bad in (good[:-1], good[:100], b'', good[:60] + b'\1' + good[61:]):
            with self.assertRaises(flash.Stopped):
                flash.image_bytes(bad)
        smaller = {**flash.LAYOUT, 'app1': (0x340000, 0x200000)}
        with self.assertRaisesRegex(flash.Stopped, 'different partition layout'):
            flash.check_layout(b'\0' * 0x8000 + partitions(smaller).ljust(4096, b'\xff'))
        with self.assertRaisesRegex(flash.Stopped, 'damaged'):
            flash.saved_counters(nvs(COUNTERS).replace(b'_1001', b'_1009'))

    def test_startup_is_healthy_only_once_complete(self):
        good = startup('app1', NEW)
        self.assertTrue(flash.started_healthy(good, 'app1', NEW))
        self.assertFalse(flash.started_healthy(good[:-1], 'app1', NEW))
        self.assertFalse(flash.started_healthy(startup('app1', NEW, healthy=False), 'app1', NEW))
        for bad in (good + good, good.replace(b'0xc ', b'0x7 '), good + b'Brownout detector was triggered\n'):
            with self.assertRaises(flash.NeedsLook):
                flash.started_healthy(bad, 'app1', NEW)

    def test_new_fields_are_not_changes_but_lost_values_are(self):
        before, after = controller_state(), controller_state()
        after['shades'][0]['brandNew'] = 5
        after['shades'][0]['position'] = 0
        self.assertEqual(flash.changes(before, after), [])
        del after['shades'][0]['name']
        self.assertEqual(flash.changes(before, after), ['shades[0].name'])

    def test_waits_for_a_busy_updater(self):
        controller = flash.Controller('192.0.2.1')
        replies = [{'updatePhase': 'checking', 'updateBusy': True}, {'updateBootPending': True}, {'updatePhase': 'idle'}]
        with patch.object(controller, 'updater', side_effect=replies), patch('time.sleep'):
            controller.wait_until_idle(5, self.said.append)
        self.assertEqual(self.said, ['Waiting: its updater is busy (checking).'])
        with patch.object(controller, 'updater', return_value=replies[0]), self.assertRaisesRegex(flash.Stopped, 'busy'):
            controller.wait_until_idle(0, self.said.append)

    def test_upload_is_one_request_with_only_the_firmware(self):
        requests, replies = [], [(202, {'status': 'QUEUED', 'operationGeneration': '77'}), (503, {'desc': 'Not now.'}), (200, {})]

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                requests.append((self.path, self.rfile.read(int(self.headers['Content-Length']))))
                status, body = replies[len(requests) - 1]
                self.send_response(status)
                self.end_headers()
                self.wfile.write(json.dumps(body).encode())

            def log_message(self, *args):
                pass

        server = HTTPServer(('127.0.0.1', 0), Handler)
        self.addCleanup(server.server_close)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        controller, build = flash.Controller(f'127.0.0.1:{server.server_port}'), flash.Build(self.artifacts)
        self.assertEqual(controller.upload(build), '77')
        for message in ('HTTP 503. Not now', 'may or may not'):
            with self.assertRaisesRegex(flash.NeedsLook, message):
                controller.upload(build)
        self.assertEqual([path for path, _ in requests], ['/updateFirmware'] * 3)
        self.assertEqual(requests[0][1].count(build.image), 1)
        self.assertIn(b'.ino.c0ffee00.bin"', requests[0][1])

    def test_exit_status_and_advice(self):
        def run(error, started):
            def install(job, *args):
                if started:
                    (job.folder / 'upload-started.json').write_text('{}')
                raise error
            output = io.StringIO()
            with patch.object(flash.Job, 'install', install), patch.dict('os.environ', XDG_STATE_HOME=str(self.root)), \
                    contextlib.redirect_stderr(output), contextlib.redirect_stdout(output):
                code = flash.main(['install', str(self.artifacts), '--host', '192.0.2.1', '--port', '/dev/null'])
            return code, "Don't upload again" in output.getvalue()
        self.assertEqual(run(flash.Stopped('no'), False), (1, False))
        self.assertEqual(run(flash.NeedsLook('hm'), True), (2, True))
        self.assertEqual(run(OSError(), False), (1, False))
        self.assertEqual(run(OSError(), True), (2, True))


if __name__ == '__main__':
    unittest.main()
