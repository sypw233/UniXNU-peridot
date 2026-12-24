"""Bounded fastboot session on the peridot bootloader's WinUSB interface."""
import contextlib
import time
import usb.core
import usb.util


class StaleFastboot(RuntimeError):
    """The selected USB interface has no verified fastboot session."""


def _serial_number(device):
    """Read the serial without letting libusb's cached langid fail the probe."""
    try:
        return device.serial_number
    except (ValueError, usb.core.USBError):
        try:
            return usb.util.get_string(device, device.iSerialNumber, langid=0x0409)
        except (ValueError, usb.core.USBError):
            return None


def enumerated_devices():
    """List USB descriptors without claiming endpoints or sending commands."""
    import libusb_package
    return list(libusb_package.find(find_all=True, idVendor=0x18d1, idProduct=0xd00d))


def devices():
    """Perform a one-shot live inventory for manual diagnostics."""
    live = []
    for dev in enumerated_devices():
        try:
            with _claim(dev, lambda _: None):
                live.append(dev)
        except StaleFastboot:
            continue
    return live


@contextlib.contextmanager
def _claim(dev, trace, product='peridot'):
    try:
        try:
            dev.default_timeout = 4000
            trace(f'USB bus={dev.bus} path={dev.port_numbers} address={dev.address}')
            interfaces = [i for i in dev.get_active_configuration() if
                          (i.bInterfaceClass, i.bInterfaceSubClass, i.bInterfaceProtocol) == (255, 66, 3)]
            if len(interfaces) != 1:
                raise RuntimeError('No unique fastboot interface')
            interface = interfaces[0]
            bulk = [e for e in interface if usb.util.endpoint_type(e.bmAttributes) == usb.util.ENDPOINT_TYPE_BULK]
            if sorted(e.bEndpointAddress for e in bulk) != [0x01, 0x81]:
                raise RuntimeError('Unexpected peridot bulk endpoints')
            packet = next(e.wMaxPacketSize for e in bulk if e.bEndpointAddress == 0x81)
            trace(f'Claiming interface={interface.bInterfaceNumber} endpoints=01/81 packet={packet}')
            usb.util.claim_interface(dev, interface.bInterfaceNumber)
            session = Session(dev, trace, packet)
            session.check_product(product)
        except StaleFastboot:
            raise
        except (OSError, RuntimeError, ValueError) as exc:
            raise StaleFastboot(f'stale-fastboot: {exc}') from exc
        yield session
    finally:
        usb.util.dispose_resources(dev)


@contextlib.contextmanager
def connect(serial, trace=print):
    found = []
    for dev in enumerated_devices():
        if _serial_number(dev) == serial:
            found.append(dev)
        else:
            usb.util.dispose_resources(dev)
    if len(found) != 1:
        for dev in found:
            usb.util.dispose_resources(dev)
        raise StaleFastboot(f'stale-fastboot: expected one 18d1:d00d interface for {serial}, got {len(found)}')
    with _claim(found[0], trace) as session:
        yield session


@contextlib.contextmanager
def connect_resident(trace=print):
    """Claim the resident DarwinBoot fastboot server (product unixnu-peridot).

    This is the UEFI-side server kept alive by fastbootdebug=1, not the
    bootloader's fastboot.  Its USB serial string is the fixed xunloader, so the
    exact product reply is the identity check.
    """
    found = enumerated_devices()
    if len(found) != 1:
        for dev in found:
            usb.util.dispose_resources(dev)
        raise StaleFastboot(f'stale-fastboot: expected one 18d1:d00d interface, got {len(found)}')
    with _claim(found[0], trace, product='unixnu-peridot') as session:
        yield session


class Session:
    def __init__(self, device, trace, packet=512):
        self.dev, self.trace = device, trace
        self.packet = packet
        self.submitted = False
        self.capacity = None
        self.product_verified = False
        self.product = None
        self.stale = False

    def _write(self, data):
        if self.stale:
            raise StaleFastboot('stale-fastboot: previous response was not verified')
        if self.dev.write(0x01, data, timeout=5000) != len(data):
            raise RuntimeError('Short fastboot bulk OUT')

    def _reply(self, expected=b'OKAY', timeout=5000):
        deadline = time.monotonic() + timeout / 1000
        for _ in range(128):
            remaining = int((deadline - time.monotonic()) * 1000)
            if remaining <= 0:
                raise TimeoutError('Fastboot response deadline')
            reply = bytes(self.dev.read(0x81, self.packet, timeout=remaining))
            status, body = reply[:4], reply[4:]
            if status == expected:
                return body
            if status != b'INFO':
                raise RuntimeError(f'Fastboot response {status!r} {body!r}, expected {expected!r}')
        raise RuntimeError('Too many fastboot INFO replies')

    def _get(self, name):
        start = time.monotonic()
        self.trace(f'OUT getvar:{name}')
        try:
            self._write(b'getvar:' + name.encode('ascii'))
            sent = time.monotonic()
            self.trace(f'OUT completed in {(sent-start)*1000:.1f} ms')
            result = self._reply().decode('ascii', 'replace')
        except (OSError, RuntimeError) as exc:
            self.stale = True
            raise StaleFastboot(f'stale-fastboot: getvar:{name}: {exc}') from exc
        self.trace(f'IN OKAY {name}={result!r} in {(time.monotonic()-sent)*1000:.1f} ms')
        return result

    def check_product(self, expected='peridot'):
        if not self.product_verified:
            product = self._get('product')
            if product != expected:
                self.stale = True
                raise StaleFastboot(f'stale-fastboot: unexpected fastboot product {product!r}')
            self.product = product
            self.product_verified = True

    def check_bootloader(self):
        self.check_product()
        if self._get('is-userspace') != 'no':
            raise ValueError('Expected bootloader fastboot')

    def check_resident(self):
        """Verify the DarwinBoot resident fastboot server."""
        self.check_product('unixnu-peridot')
        state = self._get('kernel')
        if state not in ('started', 'idle'):
            raise ValueError(f'Unexpected resident kernel state {state!r}')
        return state

    def resident_result(self):
        self.check_product('unixnu-peridot')
        return self._get('result')

    def resident_log(self, timeout=30000):
        """Stage and fetch the resident log (UEFI log, kernel log and msgbuf)."""
        if not self.product_verified or self.product != 'unixnu-peridot' or self.submitted:
            raise ValueError('Resident log requires a verified DarwinBoot session')
        self.trace('OUT oem log')
        self._write(b'oem log')
        staged = self._reply().decode('ascii', 'replace')
        self.trace(f'IN OKAY oem log={staged!r}')
        self.trace('OUT get_staged')
        self._write(b'get_staged')
        deadline = time.monotonic() + timeout / 1000
        buffer = bytearray()
        need = None
        while True:
            if need is not None and len(buffer) >= 12 + need:
                return bytes(buffer[12:12 + need])
            remaining = int((deadline - time.monotonic()) * 1000)
            if remaining <= 0:
                raise TimeoutError('Resident log transfer deadline')
            chunk = bytes(self.dev.read(0x81, self.packet, timeout=remaining))
            if not chunk:
                raise RuntimeError('Empty resident log chunk')
            buffer += chunk
            if need is None and len(buffer) >= 12:
                header = bytes(buffer[:12])
                if not header.startswith(b'DATA'):
                    raise RuntimeError(f'Unexpected resident log header {header!r}')
                need = int(header[4:].decode('ascii'), 16)

    def reboot(self):
        """Cold reset through the resident DarwinBoot fastboot server."""
        if not self.product_verified or self.submitted:
            raise ValueError('Reboot requires an unsubmitted verified session')
        self.submitted = True
        self.trace('OUT reboot')
        self._write(b'reboot')
        try:
            self._reply(timeout=5000)
            self.trace('IN OKAY reboot')
        except (OSError, RuntimeError, TimeoutError) as exc:
            self.trace(f'IN reboot status unavailable: {exc}')

    def check(self):
        self.capacity = None
        self.check_bootloader()
        for key, value in [('current-slot', 'b'), ('unlocked', 'yes')]:
            if self._get(key) != value:
                raise ValueError(f'Unexpected fastboot {key}')
        self.capacity = int(self._get('max-download-size'), 0)

    def reboot_android(self):
        if not self.product_verified or self.submitted:
            raise ValueError('Android reboot requires a verified recovery session')
        self.submitted = True
        self.trace('OUT reboot')
        self._write(b'reboot')
        self._reply()
        self.trace('IN OKAY reboot')

    def boot(self, image):
        if self.submitted or not self.capacity or not 0 < len(image) <= self.capacity or image[:8] != b'ANDROID!':
            raise ValueError('Unchecked device, invalid image size/header or duplicate boot')
        self.submitted = True
        length = f'{len(image):08x}'.encode('ascii')
        self.trace(f'OUT download:{length.decode()}')
        self._write(b'download:' + length)
        accepted = self._reply(b'DATA')
        # Keep the product reply exact. DATA on this transport may carry
        # trailing NUL padding after the eight hexadecimal length digits.
        if accepted.rstrip(b'\0').lower() != length:
            self.stale = True
            raise StaleFastboot(
                f'stale-fastboot: download requested {length!r}, received DATA {accepted!r}'
            )
        self.trace(f'IN DATA {accepted!r}')
        start = time.monotonic()
        block = 1024 * 1024
        for offset in range(0, len(image), block):
            if time.monotonic() - start > 90:
                raise TimeoutError('Fastboot image download deadline')
            self._write(image[offset:offset + block])
        self._reply(timeout=10000)
        self.trace(f'IN OKAY download {len(image)} bytes in {time.monotonic()-start:.3f}s')
        self._write(b'boot')
        self.trace('OUT boot completed')
        try:
            self._reply(timeout=15000)
        except OSError as exc:
            # A completed transfer and a lost status are not an acknowledgement.
            self.trace(f'IN boot status unavailable: {exc}')
            return 'unconfirmed'
        self.trace('IN OKAY boot')
        return 'acknowledged'
