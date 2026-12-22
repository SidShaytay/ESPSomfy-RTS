#!/usr/bin/env python3
"""Back up a LILYGO T-Embed CC1101 and install one firmware build on it.

  check    look at a build only; doesn't touch the controller
  backup   save the controller's state; writes nothing to it
  install  back up, upload the build once, watch the restart, compare settings

The build is the artifacts folder that tools/build-lilygo.sh makes. Only the
inactive firmware slot is ever written, by the controller itself. Backing up
restarts the controller once, and installing restarts it again. Nothing moves
a shutter.

Exit status: 0 done, 1 stopped with the running firmware unchanged,
2 needs a look: the result isn't known, or something differs afterwards.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
import zlib

sys.path.append(str(Path(__file__).resolve().parents[1] / 'test' / 'e2e'))
from proto_client import ProtoClient, Schema, run_sync  # noqa: E402

FLASH_BYTES = 0x1000000
# Bootloader, partition table, saved settings with the counters, and the
# record of which firmware slot starts.
QUICK_BYTES = 0x10000
LAYOUT = {'nvs': (0x9000, 0x5000), 'otadata': (0xe000, 0x2000), 'app0': (0x10000, 0x330000),
          'app1': (0x340000, 0x330000), 'spiffs': (0x670000, 0x180000), 'coredump': (0x7f0000, 0x10000)}
SETTINGS = ('general', 'network', 'radio', 'security', 'mqtt')
BUSY_PHASES = ('queued', 'checking', 'preparing', 'prepared', 'downloading', 'verifying',
               'writing', 'written', 'cleanupPending', 'retryWaiting')
HEALTHY = 'OTA health confirmed=1'


class Stopped(Exception):
    """The running firmware is unchanged."""


class NeedsLook(Exception):
    """The result isn't known, or it isn't what it should be."""


def need(condition, message):
    if not condition:
        raise Stopped(message)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


# --- What's in flash ---------------------------------------------------------

def check_layout(raw):
    """The partition table must be exactly the one these builds use."""
    table, found = raw[0x8000:0x9000], {}
    for i in range(0, len(table), 32):
        row = table[i:i + 32]
        if row[:2] == b'\xeb\xeb':
            need(hashlib.md5(table[:i]).digest() == row[16:], 'The partition table is damaged.')
            need(found == LAYOUT, 'The controller has a different partition layout. This tool can only update the same layout.')
            return
        magic, _, _, offset, size, label, _ = struct.unpack('<HBBII16sI', row)
        if magic != 0x50aa:
            break
        found[label.split(b'\0')[0].decode('ascii', 'replace')] = (offset, size)
    raise Stopped('No valid partition table was found.')


def active_slot(raw):
    """The slot that starts now; its firmware must already be confirmed."""
    rows = []
    for offset in (0xe000, 0xf000):
        row = raw[offset:offset + 32]
        sequence, state, crc = struct.unpack('<I20xII', row)
        if sequence != 0xffffffff and crc == zlib.crc32(row[:4], 0xffffffff):
            rows.append((sequence, state))
    need(rows, 'The record of which firmware starts is missing or damaged.')
    sequence, state = max(rows)
    need(state == 2, 'The running firmware has not been confirmed yet. Wait until it has run for a few minutes, then try again.')
    return 'app%d' % ((sequence - 1) % 2)


def saved_counters(nvs):
    """The rolling codes saved in NVS, by remote address. Reads no other value."""
    entries, namespaces = [], {}
    for start in range(0, len(nvs), 4096):
        page = nvs[start:start + 4096]
        state, sequence = struct.unpack_from('<II', page)
        if state == 0xffffffff:
            continue
        need(struct.unpack_from('<I', page, 28)[0] == zlib.crc32(page[4:28], 0xffffffff), 'The saved settings are damaged.')
        index = 0
        while index < 126:
            if page[32 + index // 4] >> (index % 4 * 2) & 3 != 2:
                index += 1
                continue
            entry = page[64 + index * 32:96 + index * 32]
            namespace, kind, span = entry[:3]
            need(1 <= span <= 126 - index and struct.unpack_from('<I', entry, 4)[0] ==
                 zlib.crc32(entry[:4] + entry[8:], 0xffffffff), 'The saved settings are damaged.')
            if kind in (0x21, 0x41, 0x42):
                size, crc = struct.unpack_from('<H2xI', entry, 24)
                data = page[96 + index * 32:96 + index * 32 + size]
                need(size <= (span - 1) * 32 and crc == zlib.crc32(data, 0xffffffff), 'The saved settings are damaged.')
            key = entry[8:24].split(b'\0')[0].decode('ascii', 'replace')
            if namespace == 0 and kind == 0x01:
                namespaces[entry[24]] = key
            elif kind == 0x02:
                entries.append((sequence, index, namespace, key, struct.unpack_from('<H', entry, 24)[0]))
            index += span
    return {int(key[1:]): value for _, _, namespace, key, value in sorted(entries)
            if namespaces.get(namespace) == 'ShadeCodes' and re.fullmatch(r'_\d+', key)}


def image_bytes(data):
    """Length of the ESP32-S3 app image at the start of data, once its checksums pass."""
    try:
        need(data[0] == 0xe9 and data[12] == 9 and 1 <= data[1] <= 16 and data[23] == 1, 'Not an ESP32-S3 firmware image.')
        cursor, checksum = 24, 0xef
        for _ in range(data[1]):
            length = struct.unpack_from('<I', data, cursor + 4)[0]
            block = data[cursor + 8:cursor + 8 + length]
            need(len(block) == length, 'The firmware image is cut short.')
            # XOR of all bytes, a word at a time.
            value = 0
            for (word,) in struct.iter_unpack('<Q', block + b'\0' * (-length % 8)):
                value ^= word
            for byte in value.to_bytes(8, 'little'):
                checksum ^= byte
            cursor += 8 + length
        end = (cursor + 16) & ~15
        need(data[end - 1] == checksum and hashlib.sha256(data[:end]).digest() == data[end:end + 32],
             'The firmware image is damaged.')
    except (IndexError, struct.error):
        raise Stopped('The firmware image is cut short.') from None
    return end + 32


# --- The build ---------------------------------------------------------------

class Build:
    def __init__(self, folder):
        self.folder = Path(folder)
        files = {}
        for name in ('firmware.bin', 'firmware.elf', 'bootloader.bin', 'partitions.bin', 'update-source.json', 'flash-manifest.json'):
            path = self.folder / name
            need(path.is_file(), f'{name} is missing. Give the artifacts folder made by tools/build-lilygo.sh.')
            files[name] = path.read_bytes()
        self.files, self.image = files, files['firmware.bin']
        source, manifest = json.loads(files['update-source.json']), json.loads(files['flash-manifest.json'])
        identity = source['identity']
        need(not source['source']['dirty'] and not manifest['source']['dirty'], 'This build has uncommitted changes. Commit them and build again.')
        need(manifest['target']['environment'] == 'lilygo-t-embed-cc1101' and manifest['target']['assets_mode'] == 'bundled',
             'This build is for a different board.')
        need(image_bytes(self.image) == len(self.image) < LAYOUT['app0'][1], 'firmware.bin is not a plain firmware image that fits its slot.')
        self.elf = self.image[176:208].hex()
        need(sha256(files['firmware.elf']) == self.elf, 'firmware.elf does not belong to firmware.bin.')
        need(identity['source_sha'] == manifest['source']['revision'] and self.image.count(identity['marker'].encode() + b'\0') == 1,
             'The build record does not match firmware.bin.')
        need(self.image.count(HEALTHY.encode() + b'\0') == 1, 'This build cannot report that it started properly.')
        need(b'STACK_AUDIT schema=1' not in self.image, 'This is a stack measurement build, not one to install.')
        self.commit, self.version, self.sha256 = identity['source_sha'], identity['version'], sha256(self.image)

    def check_against(self, raw):
        for name, offset in (('bootloader.bin', 0), ('partitions.bin', 0x8000)):
            data = self.files[name]
            need(raw[offset:offset + len(data)] == data, f"The controller's {name[:-4]} differs from this build's. A firmware upload can't change that.")


# --- Starting up -------------------------------------------------------------

FAULT = re.compile(r'Guru Meditation|\bpanic\b|canary|stack smashing|stack overflow|abort\(\)|assert failed|ESP_ERROR_CHECK failed|'
                   r'watchdog|\bwdt\b|CORRUPT HEAP|heap corruption|Bad head|Bad tail|Brownout detector|\bOOM\b|out of memory|'
                   r'malloc failed|allocation failed|failed to allocate|Alloc of \d+ bytes.*failed', re.I)
RUNNING = re.compile(r'LCD running slot=(app[01]) elfSHA256=([0-9a-f]{64})')


def started_healthy(data, slot, elf):
    """True once the new firmware has started exactly once and confirmed itself.

    False while that is still under way. Raises if anything else happened.
    """
    text = data.decode('utf-8', 'replace').replace('\r', '')
    if FAULT.search(text):
        raise NeedsLook('The controller reported a crash or a memory problem.')
    text = text[:text.rfind('\n') + 1]
    boots = [m.start() for m in re.finditer(r'ESP-ROM:', text)]
    resets = re.findall(r'\brst:(0x[0-9a-f]+)', text)
    running = list(RUNNING.finditer(text))
    healthy = [m.start() for m in re.finditer(re.escape(HEALTHY), text)]
    if max(map(len, (boots, resets, running, healthy))) > 1:
        raise NeedsLook('The controller restarted more than once.')
    if resets and resets[0] != '0xc':
        raise NeedsLook('The controller restarted for an unexpected reason.')
    if running and running[0].groups() != (slot, elf):
        raise NeedsLook('A different firmware started than the one that was uploaded.')
    if not (boots and running and healthy):
        return False
    if not boots[0] < running[0].start() < healthy[0]:
        raise NeedsLook('The startup messages came in the wrong order.')
    return True


# --- The controller over the network -----------------------------------------

class NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


class Controller:
    def __init__(self, host):
        self.host = host
        self.http = urllib.request.build_opener(urllib.request.ProxyHandler({}), NoRedirect())

    def get(self, path, limit=65536, timeout=5):
        with self.http.open(f'http://{self.host}{path}', timeout=timeout) as response:
            data = response.read(limit + 1)
        if len(data) > limit:
            raise ValueError('reply too long')
        return data

    def session(self):
        need(json.loads(self.get('/loginContext')).get('type', 0) == 0,
             "The controller asks for a login, which this tool doesn't support yet. Use the web page to update it.")
        client, schema = ProtoClient(self.host, timeout=5), Schema()
        try:
            _, frames, _ = run_sync(client, schema, timeout=15)
        except BaseException:
            client.close()
            raise
        return client, schema, [schema.expand(f['d']) for f in frames]

    @staticmethod
    def ask(client, schema, kind, fields):
        message = client.send(schema.type_numbers[kind], {schema.keys[k]: v for k, v in fields.items()}, with_id=True)
        return schema.expand(client.recv_until(lambda f: f.get('id') == message, timeout=6)[-1]['d'])

    def state(self):
        """Everything an update must keep. Holds credentials: save it privately, never print it."""
        client, schema, frames = self.session()
        try:
            state = {name: [x for f in frames for x in f.get(name, [])] for name in ('rooms', 'shades', 'groups')}
            for name in ('header', 'status'):
                state[name] = {k: v for f in frames for k, v in f.get(name, {}).items()}
            state['settings'] = {}
            for section in SETTINGS:
                reply = self.ask(client, schema, 'getSettings', {'section': section})
                need(reply.pop('ok', False), f'The controller did not return its {section} settings.')
                state['settings'][section] = reply
            state['defaults'] = {name: schema.default(name) for name in schema.keys}
        finally:
            client.close()
        need(all(not shade.get(key) for shade in state['shades'] for key in ('direction', 'tiltDirection')),
             'A shutter is moving. Try again when it has stopped.')
        return state

    def updater(self):
        client, schema, _ = self.session()
        try:
            need('gitUpdate' in schema.type_numbers, "The controller's firmware is too old for this tool.")
            return self.ask(client, schema, 'gitUpdate', {})
        finally:
            client.close()

    def wait_until_idle(self, seconds, say=print):
        deadline, told = time.monotonic() + seconds, False
        while True:
            status = self.updater()
            if status.get('updateBootPending'):
                why = 'it is still confirming its current firmware'
            elif status.get('updateBusy') or status.get('updatePhase') in BUSY_PHASES:
                why = f"its updater is busy ({status.get('updatePhase')})"
            else:
                return
            need(time.monotonic() < deadline, f'The controller cannot take an update: {why}.')
            if not told:
                say(f'Waiting: {why}.')
                told = True
            time.sleep(2)

    def upload(self, build):
        """Send the firmware once. Returns the operation the controller gave it."""
        boundary = 'espsomfy-' + secrets.token_hex(16)
        body = (f'--{boundary}\r\nContent-Disposition: form-data; name="file"; filename="ESPSomfy-RTS.ino.{build.commit[:8]}.bin"\r\n'
                'Content-Type: application/octet-stream\r\n\r\n').encode() + build.image + f'\r\n--{boundary}--\r\n'.encode()
        request = urllib.request.Request(f'http://{self.host}/updateFirmware', data=body, method='POST',
                                         headers={'Content-Type': 'multipart/form-data; boundary=' + boundary})
        try:
            with self.http.open(request, timeout=60) as response:
                status, reply = response.status, json.loads(response.read(16384))
            operation = str(reply.get('operationGeneration', ''))
            if status != 202 or reply.get('status') != 'QUEUED' or not re.fullmatch('[1-9][0-9]{0,19}', operation):
                raise ValueError('unexpected reply')
            return operation
        except urllib.error.HTTPError as error:
            with error:
                try:
                    reason = str(json.loads(error.read(4096)).get('desc', ''))[:300]
                except (OSError, ValueError, AttributeError):
                    reason = ''
            raise NeedsLook(f'The controller answered the upload with HTTP {error.code}. {reason}') from None
        except (OSError, ValueError) as error:
            raise NeedsLook(f'The upload was cut off ({type(error).__name__}), so it may or may not have arrived.') from None

    def progress(self, operation):
        """The upload's status, or None while the controller can't say."""
        try:
            return json.loads(self.get('/firmwareStatus?operationGeneration=' + operation, timeout=1))
        except (OSError, ValueError):
            return None


# --- The board over USB ------------------------------------------------------

class Board:
    """Reads flash and startup messages. Has no way to write flash."""

    def __init__(self, port, log):
        self.port, self.log = port, log
        self.serial, self.data, self.error, self.closing = None, bytearray(), None, False

    @staticmethod
    def find():
        ports = sorted(Path('/dev/serial/by-id').glob('usb-Espressif_USB_JTAG_serial_debug_unit_*'))
        need(ports, 'No controller was found on USB. Connect it, or give its port with --port.')
        need(len(ports) == 1, 'More than one board is connected. Choose one with --port.')
        return str(ports[0])

    def check_free(self):
        device = Path(self.port).resolve()
        need(device.exists(), f'{self.port} is not there.')
        for process in Path('/proc').glob('[0-9]*'):
            try:
                if any(fd.resolve() == device for fd in (process / 'fd').iterdir()):
                    name = (process / 'comm').read_text().strip()
                    raise Stopped(f'Another program is using the USB port: {name} (process {process.name}). Stop it first.')
            except OSError:
                continue

    def esptool(self, *command, before='no_reset', timeout=60):
        result = subprocess.run([sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', self.port, '--baud', '921600',
                                 '--before', before, '--after', 'no_reset', *command],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        with self.log.with_name('esptool.log').open('a') as log:
            log.write(result.stdout)
        need(result.returncode == 0, f'Reading the board over USB failed ({command[0]}). See esptool.log in the backup folder.')
        return result.stdout

    def read(self, server_id, size, output):
        chip = self.esptool('chip_id', before='default_reset')
        mac = re.search(r'MAC: ((?:[0-9a-f]{2}:){5}[0-9a-f]{2})', chip, re.I)
        need(mac and server_id and mac[1].replace(':', '').upper().endswith(server_id.upper()),
             'The board on USB is not the controller at --host.')
        need('16MB' in self.esptool('flash_id'), 'The board does not have 16 MB of flash.')
        security = self.esptool('get_security_info')
        need('Secure Boot: Disabled' in security and 'Flash Encryption: Disabled' in security,
             'The board uses secure boot or flash encryption, which this tool does not support.')
        self.esptool('read_flash', '0x0', hex(size), str(output), timeout=600)
        need(output.stat().st_size == size, 'The backup is incomplete.')

    def start(self):
        """Restart into the installed firmware, and keep listening from then on."""
        import serial
        import termios
        port = serial.Serial(port=None, baudrate=115200, timeout=.2)
        port.dtr = port.rts = False
        port.port = self.port
        port.open()
        # Closing the port must not restart the board.
        attributes = termios.tcgetattr(port.fileno())
        attributes[2] &= ~termios.HUPCL
        termios.tcsetattr(port.fileno(), termios.TCSANOW, attributes)
        self.serial = port
        threading.Thread(target=self._listen, daemon=True).start()
        port.rts = True
        time.sleep(.2)
        port.rts = False

    def _listen(self):
        try:
            with self.log.open('ab') as log:
                while not self.closing:
                    block = self.serial.read(4096)
                    if block:
                        self.data += block
                        log.write(block)
                        log.flush()
        except Exception as error:  # Any end of listening matters, whatever its cause.
            if not self.closing:
                self.error = type(error).__name__

    def heard(self, since=0):
        if self.error:
            raise NeedsLook(f'The USB connection was lost ({self.error}), so the restart could not be watched.')
        return bytes(self.data[since:])

    def running(self):
        found = RUNNING.findall(self.heard().decode('utf-8', 'replace'))
        return found[-1] if found else None

    def close(self):
        self.closing = True
        if self.serial:
            time.sleep(.3)
            self.serial.close()


# --- Putting it together -----------------------------------------------------

def changes(before, after):
    """Paths of the settings, rooms, shutters and groups that differ. Never their values.

    A field the older firmware doesn't have isn't a change.
    """
    found = []

    def value(record, key, state):
        return record[key] if key in record else state['defaults'].get(key)

    def compare(a, b, path):
        if isinstance(a, dict) and isinstance(b, dict):
            for key in sorted(set(a) | set(b)):
                if key in a or key in before['defaults']:
                    compare(value(a, key, before), value(b, key, after), f'{path}.{key}')
        elif isinstance(a, list) and isinstance(b, list) and len(a) == len(b):
            for index, pair in enumerate(zip(a, b)):
                compare(*pair, f'{path}[{index}]')
        elif a != b:
            found.append(path)

    for name in ('settings', 'rooms', 'shades', 'groups'):
        compare(before[name], after[name], name)
    return found


def check_counters(saved, state):
    """Every rolling code in the backup must be the one in use."""
    remotes = [r for name in ('shades', 'groups') for r in state[name]]
    remotes += [r for shade in state['shades'] for r in shade.get('linkedRemotes', [])]
    wrong = sum(saved.get(r['remoteAddress']) != r.get('lastRollingCode', 0) for r in remotes)
    need(not wrong, f'{wrong} of {len(remotes)} rolling codes in the backup differ from the ones in use. Nothing was installed.')
    return len(remotes)


class Job:
    def __init__(self, controller, board, folder, say=print):
        self.controller, self.board, self.folder, self.say = controller, board, folder, say
        self.record = {'started': time.time()}

    def save(self, name, value):
        with (self.folder / name).open('x' if name != 'result.json' else 'w') as output:
            json.dump(value, output, indent=2)

    def backup(self, full, wait):
        self.board.check_free()
        self.controller.wait_until_idle(wait, self.say)
        before = self.controller.state()
        self.save('before.json', before)
        portable = self.controller.get('/backup', limit=2097152, timeout=15)
        need(len(portable) > 100, 'The controller returned an empty settings backup.')
        (self.folder / 'controller.backup').write_bytes(portable)
        size = FLASH_BYTES if full else QUICK_BYTES
        path = self.folder / ('flash-16mb.bin' if full else 'flash-first-64kb.bin')
        self.say('Backing up all 16 MB of flash; this takes about 3 minutes.' if full else 'Backing up the settings and counters.')
        try:
            self.board.read(before['header'].get('serverId'), size, path)
        finally:
            # Nothing has been written, so starting the installed firmware again is always safe.
            self.board.start()
        raw = path.read_bytes()
        (self.folder / 'SHA256SUMS').write_text(f'{sha256(raw)}  {path.name}\n')
        check_layout(raw)
        slot = active_slot(raw)
        elf = self.wait_for_start()
        need(elf[0] == slot, 'The controller started a different firmware slot than its records say.')
        if full:
            for name in ('app0', 'app1'):
                offset, capacity = LAYOUT[name]
                app = raw[offset:offset + capacity]
                if name == slot:
                    app = app[:image_bytes(app)]
                    need(app[176:208].hex() == elf[1], 'The backed-up firmware is not the one that is running.')
                    (self.folder / 'previous-firmware.bin').write_bytes(app)
        now = self.controller.state()
        need(not changes(before, now), 'Something changed on the controller during the backup. Run it again.')
        nvs, length = LAYOUT['nvs']
        count = check_counters(saved_counters(raw[nvs:nvs + length]), now)
        self.record.update(backup='full' if full else 'quick', backup_sha256=sha256(raw), previous_slot=slot,
                           previous_elf_sha256=elf[1], counters_checked=count)
        self.save('result.json', self.record)
        self.say(f'Backup checked: {count} rolling codes match, and the controller is running again.')
        return raw, before, slot

    def wait_for_start(self, seconds=60):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            running = self.board.running()
            if running:
                try:
                    self.controller.get('/loginContext', timeout=2)
                    return running
                except (OSError, ValueError):
                    pass
            time.sleep(.5)
        raise NeedsLook('The controller did not come back within a minute of restarting. Nothing was written to it.')

    def install(self, build, full, wait, watch):
        raw, before, slot = self.backup(full, wait)
        build.check_against(raw)
        target = 'app1' if slot == 'app0' else 'app0'
        self.record.update(commit=build.commit, version=build.version, firmware_sha256=build.sha256, elf_sha256=build.elf, slot=target)
        self.controller.wait_until_idle(wait, self.say)
        need(not changes(before, self.controller.state()), 'Something changed on the controller after the backup. Run it again.')
        since = len(self.board.heard())
        # From here on, never send it a second time.
        self.save('upload-started.json', self.record)
        self.say(f'Uploading {build.version} ({build.commit[:8]}).')
        operation = self.controller.upload(build)
        self.say('Uploaded. The controller now checks it, restarts, and needs a healthy minute to confirm it.')
        self.watch_install(operation, since, target, build.elf)
        try:
            after = self.controller.state()
        except Stopped as error:
            raise NeedsLook(f'The new firmware is running, but its settings could not be compared. {error}') from None
        self.save('after.json', after)
        different = changes(before, after)
        if different:
            raise NeedsLook('The new firmware is running, but these differ: ' + ', '.join(different))
        self.say(f'Confirmed, and nothing changed in the settings. Watching for {watch} more seconds.')
        end = time.monotonic() + watch
        while time.monotonic() < end:
            time.sleep(min(1, watch))
            started_healthy(self.board.heard(since), target, build.elf)
        self.record.update(installed=True, settings_and_counters_equal=True, finished=time.time())
        self.save('result.json', self.record)
        (self.folder.parent / 'LATEST_VERIFIED_DEPLOYMENT').write_text(f'{self.folder}\n')

    def watch_install(self, operation, since, target, elf, seconds=300):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            heard = self.board.heard(since)
            if started_healthy(heard, target, elf):
                return
            status = self.controller.progress(operation)
            if status and status.get('state') in ('error', 'cancelled') and not status.get('busy') and b'ESP-ROM:' not in heard:
                raise Stopped(f"The controller refused the update: {status.get('error') or status['state']}. "
                              'It is still running its previous firmware.')
            time.sleep(.5)
        raise NeedsLook('The new firmware was not confirmed within 5 minutes. See usb.log in the backup folder.')


def recovery_folder(name):
    parent = Path(os.environ.get('XDG_STATE_HOME') or Path.home() / '.local/state') / 'espsomfy-lilygo'
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    return Path(tempfile.mkdtemp(prefix=name + '-', dir=parent))


def parse(argv):
    parser = argparse.ArgumentParser(prog='flash-lilygo.sh', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    device = argparse.ArgumentParser(add_help=False)
    device.add_argument('--host', required=True, help="the controller's name or address")
    device.add_argument('--port', help='its USB port under /dev/serial/by-id; found automatically when only one is connected')
    device.add_argument('--quick', action='store_true', help='back up only the settings and counters, not all 16 MB of flash')
    device.add_argument('--wait', type=int, default=300, metavar='SECONDS', help='how long to wait for a busy updater (default 300)')
    build = argparse.ArgumentParser(add_help=False)
    build.add_argument('artifacts', type=Path, help='folder made by tools/build-lilygo.sh')
    commands.add_parser('check', parents=[build], help='check a build without touching the controller')
    commands.add_parser('backup', parents=[device], help='back up the controller; restarts it once')
    install = commands.add_parser('install', parents=[build, device], help='back up, then install a build; restarts it twice')
    install.add_argument('--watch', type=int, default=60, metavar='SECONDS', help='how long to keep watching afterwards (default 60)')
    args = parser.parse_args(argv)
    if args.command != 'check' and (not args.host or re.search(r'[/?#@\s]', args.host)):
        parser.error('Pass only a host name or IPv4 address to --host')
    return args


def main(argv=None):
    args = parse(argv)
    os.umask(0o077)
    board = folder = None
    try:
        build = Build(args.artifacts) if args.command != 'backup' else None
        if build:
            print(f'Build is good: {build.version} ({build.commit[:8]}), {len(build.image):,} bytes.')
        if args.command == 'check':
            return 0
        port = args.port or Board.find()
        folder = recovery_folder('install-' + build.commit[:8] if build else 'backup')
        print(f'Backup folder: {folder}')
        board = Board(port, folder / 'usb.log')
        job = Job(Controller(args.host), board, folder)
        if build:
            job.install(build, not args.quick, args.wait, args.watch)
            print('Installed and verified.')
        else:
            job.backup(not args.quick, args.wait)
        return 0
    except Stopped as error:
        print(f'Stopped: {error}', file=sys.stderr)
        return 1
    except NeedsLook as error:
        print(f'Needs a look: {error}', file=sys.stderr)
        code = 2
    except (OSError, ValueError, KeyError, AssertionError, TimeoutError, subprocess.SubprocessError) as error:
        print(f'Stopped by an unexpected problem: {type(error).__name__}.', file=sys.stderr)
        code = 2 if folder and (folder / 'upload-started.json').exists() else 1
    except KeyboardInterrupt:
        print('Interrupted.', file=sys.stderr)
        code = 2 if folder and (folder / 'upload-started.json').exists() else 1
    finally:
        if board:
            board.close()
    if code == 2:
        print("Don't upload again until you know what the controller is running. The backup folder has the logs.", file=sys.stderr)
    return code


if __name__ == '__main__':
    sys.exit(main())
