import hashlib
import errno
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import subprocess
import usb.core

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scripts'))
from peridot_test import BootStatusLost, check, IMAGE, run
from peridot_fastboot import (
    Session, StaleFastboot, connect, connect_resident, enumerated_devices, _serial_number,
)


class TestFastboot(unittest.TestCase):
    image = ROOT / 'out/artifacts/entry-test' / IMAGE

    def test_serial_string_langid_fallback(self):
        class Device:
            iSerialNumber = 3

            @property
            def serial_number(self):
                raise ValueError('The device has no langid')

        with patch('peridot_fastboot.usb.util.get_string', return_value='peridot-test') as get_string:
            dev = Device()
            self.assertEqual(_serial_number(dev), 'peridot-test')
            get_string.assert_called_once_with(dev, 3, langid=0x0409)

    def test_discovery_and_commands_share_one_product_probe(self):
        class Interface(list):
            bInterfaceNumber = 0
            bInterfaceClass = 255
            bInterfaceSubClass = 66
            bInterfaceProtocol = 3

        class Device:
            serial_number = 'peridot-test'
            bus, port_numbers, address = 2, (2, 3), 6

            def __init__(self, replies, short_write=False):
                self.replies = iter(replies)
                self.writes = []
                self.short_write = short_write

            def get_active_configuration(self):
                return [Interface([
                    SimpleNamespace(bEndpointAddress=ep, bmAttributes=2, wMaxPacketSize=512)
                    for ep in (0x01, 0x81)
                ])]

            def write(self, endpoint, data, timeout):
                assert endpoint == 0x01
                self.writes.append(data)
                return len(data) - self.short_write

            def read(self, endpoint, length, timeout):
                assert endpoint == 0x81 and length == 512
                reply = next(self.replies)
                if isinstance(reply, Exception):
                    raise reply
                return reply

        pipe = OSError(errno.EPIPE, 'Pipe error')
        replies = [b'OKAYperidot', b'OKAYno', b'OKAYb', b'OKAYyes', b'OKAY0x1000']
        with patch('peridot_fastboot.usb.util.claim_interface') as claim, patch(
            'peridot_fastboot.usb.util.dispose_resources'
        ), patch('libusb_package.find') as find:
            live = Device(replies)
            find.return_value = [live]
            for _ in range(3):
                self.assertEqual(enumerated_devices(), [live])
            self.assertEqual(live.writes, [])
            claim.assert_not_called()
            with connect('peridot-test', lambda _: None) as session:
                session.check()
            claim.assert_called_once_with(live, 0)
            self.assertEqual(live.writes, [
                b'getvar:product', b'getvar:is-userspace', b'getvar:current-slot',
                b'getvar:unlocked', b'getvar:max-download-size',
            ])
            for replies, short_write in [
                ([b'OKAYother'], False),
                ([b'OKAYperidot\0'], False),
                ([b'OK'], False),
                ([pipe, b'OKAYperidot'], False),
                ([TimeoutError('USB timeout')], False),
                ([], True),
            ]:
                stale = Device(replies, short_write)
                find.return_value = [stale]
                with self.assertRaisesRegex(StaleFastboot, 'stale-fastboot'):
                    with connect('peridot-test', lambda _: None):
                        self.fail('Unverified session')
                self.assertEqual(stale.writes, [b'getvar:product'])

            denied = Device([])
            find.return_value = [denied]
            claim.side_effect = usb.core.USBError('Interface claim failed')
            with self.assertRaisesRegex(StaleFastboot, 'stale-fastboot'):
                with connect('peridot-test', lambda _: None):
                    self.fail('Interface claim did not succeed')
            self.assertEqual(denied.writes, [])

    def test_sdk_status(self):
        for text, code, error in [
            ('Sending boot OKAY\nBooting OKAY', 0, None),
            ('Sending boot OKAY\nBooting FAILED (Status read failed (Too many links))', 1, BootStatusLost),
            ('Sending boot OKAY\nBooting FAILED (remote: not allowed)', 1, RuntimeError),
            ('Sending boot FAILED\nBooting OKAY', 0, RuntimeError),
            ('Sending boot OKAY\nBooting', 0, RuntimeError),
        ]:
            with self.subTest(text=text), patch('subprocess.run', return_value=subprocess.CompletedProcess([], code, text)) as cli:
                if error:
                    with self.assertRaises(error) as exc:
                        run('-s', 'x', 'boot', 'img')
                    self.assertIs(type(exc.exception), error)
                else:
                    self.assertEqual(run('-s', 'x', 'boot', 'img'), text)
                cli.assert_called_once()

    def test_resident_session_reads_staged_log(self):
        class Interface(list):
            bInterfaceNumber = 0
            bInterfaceClass = 255
            bInterfaceSubClass = 66
            bInterfaceProtocol = 3

        class Device:
            serial_number = 'xunloader'
            bus, port_numbers, address = 2, (2, 3), 6

            def __init__(self, replies):
                self.replies = iter(replies)
                self.writes = []

            def get_active_configuration(self):
                return [Interface([
                    SimpleNamespace(bEndpointAddress=ep, bmAttributes=2, wMaxPacketSize=512)
                    for ep in (0x01, 0x81)
                ])]

            def write(self, endpoint, data, timeout):
                self.writes.append(data)
                return len(data)

            def read(self, endpoint, length, timeout):
                assert endpoint == 0x81
                return next(self.replies)

        payload = b'UEFI fastboot log\nkernel log:\nhello\n'
        header = b'DATA%08x' % len(payload)
        replies = [b'OKAYunixnu-peridot', b'OKAYstarted', b'OKAYlog staged\n',
                   header[:5], header[5:] + payload[:10], payload[10:], b'OKAYrebooting\n']
        dev = Device(replies)
        with patch('peridot_fastboot.usb.util.claim_interface'), patch(
            'peridot_fastboot.usb.util.dispose_resources'
        ), patch('libusb_package.find', return_value=[dev]):
            with connect_resident(lambda _: None) as session:
                self.assertEqual(session.check_resident(), 'started')
                self.assertEqual(session.resident_log(), payload)
                session.reboot()
        self.assertEqual(dev.writes, [
            b'getvar:product', b'getvar:kernel', b'oem log', b'get_staged', b'reboot',
        ])

    def test_resident_rejects_bootloader_product(self):
        class Device:
            bus, port_numbers, address = 2, (2, 3), 6

            def __init__(self, replies):
                self.replies = iter(replies)
                self.writes = []

            def get_active_configuration(self):
                interface = type('Interface', (list,), {
                    'bInterfaceNumber': 0, 'bInterfaceClass': 255,
                    'bInterfaceSubClass': 66, 'bInterfaceProtocol': 3,
                })([
                    SimpleNamespace(bEndpointAddress=ep, bmAttributes=2, wMaxPacketSize=512)
                    for ep in (0x01, 0x81)
                ])
                return [interface]

            def write(self, endpoint, data, timeout):
                self.writes.append(data)
                return len(data)

            def read(self, endpoint, length, timeout):
                return next(self.replies)

        dev = Device([b'OKAYperidot'])
        with patch('peridot_fastboot.usb.util.claim_interface'), patch(
            'peridot_fastboot.usb.util.dispose_resources'
        ), patch('libusb_package.find', return_value=[dev]):
            with self.assertRaisesRegex(StaleFastboot, 'unexpected fastboot product'):
                with connect_resident(lambda _: None):
                    self.fail('bootloader product is not a resident session')
        self.assertEqual(dev.writes, [b'getvar:product'])

    def test_usb(self):
        class Device:
            def __init__(self, replies):
                self.replies = iter(replies)
                self.writes = []

            def write(self, ep, data, timeout):
                self.writes.append(data)
                return len(data)

            def read(self, ep, length, timeout):
                assert ep == 0x81 and length == 512 and 0 < timeout <= 15000
                reply = next(self.replies)
                if isinstance(reply, Exception):
                    raise reply
                return reply

        info = [b'OKAYperidot', b'OKAYno', b'OKAYb', b'OKAYyes', b'OKAY0x10000000']
        for data, reply, expected in [
            (b'DATA00000008', b'OKAY', 'acknowledged'),
            (b'DATA00000008\0', b'OKAY', 'acknowledged'),
            (b'DATA00000008', TimeoutError(), 'unconfirmed'),
            (b'DATA00000008', b'FAILdenied', None),
        ]:
            dev = Device(info + [data, b'INFOtest', b'OKAY', reply])
            session = Session(dev, lambda _: None)
            session.check()
            if expected:
                self.assertEqual(session.boot(b'ANDROID!'), expected)
            else:
                with self.assertRaises(RuntimeError):
                    session.boot(b'ANDROID!')
            with self.assertRaises(ValueError):
                session.boot(b'ANDROID!')
            self.assertEqual(dev.writes[5:], [b'download:00000008', b'ANDROID!', b'boot'])
        for data in (b'DATA00000009\0', b'DATA0000\0' + b'0008', b'DATA00000008junk'):
            dev = Device(info + [data])
            session = Session(dev, lambda _: None)
            session.check()
            with self.assertRaisesRegex(StaleFastboot, 'received DATA'):
                session.boot(b'ANDROID!')
            with self.assertRaises(StaleFastboot):
                session.check()
            self.assertEqual(dev.writes[5:], [b'download:00000008'])
        pipe = OSError(errno.EPIPE, 'Pipe error')
        dev = Device(info[:1] + [pipe] + info[1:])
        with self.assertRaises(StaleFastboot):
            Session(dev, lambda _: None).check()
        self.assertEqual(dev.writes, [b'getvar:product', b'getvar:is-userspace'])
        self.assertEqual(next(dev.replies), b'OKAYno')
        dev = Device([pipe, b'OKAYperidot'])
        with self.assertRaises(StaleFastboot):
            Session(dev, lambda _: None).check()
        self.assertEqual(dev.writes, [b'getvar:product'])
        dev = Device(info[:1] + [TimeoutError()])
        stalled = Session(dev, lambda _: None)
        with self.assertRaises(StaleFastboot):
            stalled.check()
        with self.assertRaises(StaleFastboot):
            stalled.check()
        with self.assertRaises(StaleFastboot):
            stalled.reboot_android()
        self.assertEqual(dev.writes, [b'getvar:product', b'getvar:is-userspace'])
        for replies, error in (
            ([b'OKAYother'], StaleFastboot),
            ([b'OKAYperidot', b'OKAYyes'], ValueError),
            (info[:3]+[b'OKAYno'], ValueError),
        ):
            dev = Device(replies)
            session = Session(dev, lambda _: None)
            with self.assertRaises(error):
                session.check()
            with self.assertRaises(ValueError):
                session.boot(b'ANDROID!')
            self.assertTrue(all(x.startswith(b'getvar:') for x in dev.writes))

    @unittest.skipUnless(image.is_file(), 'requires the locally generated entry-test image')
    def test_checks(self):
        digest = hashlib.sha256(self.image.read_bytes()).hexdigest()
        for key, value in [('product', 'other'), ('is-userspace', 'yes'), ('unlocked', 'no'),
                           ('current-slot', '?'), ('max-download-size', '0x1000'), ('devices', ''),
                           ('devices', 'x fastboot\ny fastboot'), ('digest', 'bad'), ('readonly', ''), ('boot', '')]:
            with self.subTest(key=key):
                calls = []
                replies = {'devices': 'x\tfastboot\n', 'product': 'peridot', 'is-userspace': 'no',
                           'unlocked': 'yes', 'current-slot': 'b', 'max-download-size': '0x10000000', key: value}

                def mock(*args):
                    if args == ('devices',):
                        return replies['devices']
                    if args[:3] == ('-s', 'x', 'getvar'):
                        return f'(bootloader) {args[3]}: {replies[args[3]]}\nFinished.'
                    calls.append(args)
                    return 'OK'

                if key in ('readonly', 'boot'):
                    check(self.image, digest if key == 'boot' else None, mock)
                else:
                    with self.assertRaises(ValueError):
                        check(self.image, 'bad' if key == 'digest' else digest, mock)
                self.assertEqual(calls, [('-s', 'x', 'boot', str(self.image))] if key == 'boot' else [])


if __name__ == '__main__':
    unittest.main()
