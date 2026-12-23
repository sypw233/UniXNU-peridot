from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "package/UniXNUPkg/Driver/AdvancedLogDxe/AdvancedLogDxe.c"


@unittest.skipUnless(SOURCE.is_file(), "requires the shared UniXNU AdvancedLogDxe source")
def test_advanced_logger_keeps_qr_frame_address_readable():
    text = SOURCE.read_text()

    assert "diag://%a/os2/%08x/%u/%u/%08x" in text
    assert "frame crc=%08x  payload=%08x  block=%u" in text
    assert "DrawStatus (This, 1, AddressLine);" in text
    assert "DrawStatus (This, 2, ChecksumLine);" in text


@unittest.skipUnless(SOURCE.is_file(), "requires the shared UniXNU AdvancedLogDxe source")
def test_advanced_logger_address_uses_the_same_frame_metadata_as_qr():
    text = SOURCE.read_text()

    assert "Sequence = (UINT32)(Page + Page / 4);" in text
    assert "BuildFrame (Payload, PayloadLen, Page, SessionId, PayloadChecksum, Frame);" in text
    assert "GetLe32 (Frame + ONESEND_HEADER_LENGTH + ONESEND_BLOCK_LENGTH)" in text
