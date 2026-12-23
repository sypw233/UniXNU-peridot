"""Keep Qualcomm CPU nodes owned by ArmCpu in the peridot fileset payload."""
import plistlib
import re
import sys
from pathlib import Path


def select_armcpu(xml):
    root = plistlib.loads(xml)
    entries = [(ext, personality) for ext in root['_PrelinkInfoDictionary']
               for key, personality in ext.get('IOKitPersonalities', {}).items()
               if key == 'AppleARMCPU']
    if len(entries) != 1:
        raise ValueError('Expected a single AppleARMCPU personality')
    ext, cpu = entries[0]
    if (ext.get('CFBundleIdentifier') != 'com.apple.driver.AppleARMPlatform'
            or cpu.get('IOClass') != 'AppleARMCPU'
            or cpu.get('IOProviderClass') != 'IOPlatformDevice'
            or cpu.get('IONameMatch') not in ('cpu', 'xpu')):
        raise ValueError('Unexpected AppleARMCPU configuration')
    if cpu['IONameMatch'] == 'xpu':
        return xml
    pattern = rb'<key>AppleARMCPU</key>\s*<dict>(?:(?!</dict>).)*?<key>IONameMatch</key>\s*<string>(c)pu</string>'
    match = re.search(pattern, xml, re.S)
    if not match:
        raise ValueError('Missing CPU name match in prelink XML')
    pos = match.start(1)
    updated = xml[:pos] + b'x' + xml[pos+1:]
    cpu['IONameMatch'] = 'xpu'
    if plistlib.loads(updated) != root:
        raise ValueError('Unexpected prelink metadata change')
    return updated


def stage_armcpu(source, output):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kits/XnuPrelink'))
    from fileset_match import Image
    data = source.read_bytes()
    image = Image(data)
    segment, = [s for s in image.segments if s['name'] == '__PRELINK_INFO']
    section, = [s for s in image.sections if s['segment'] == '__PRELINK_INFO' and s['name'] == '__info']
    delta = section['va'] - segment['va']
    if delta < 0 or delta + section['size'] > segment['filesize']:
        raise ValueError('Invalid prelink info range')
    start = segment['fileoff'] + delta
    xml = data[start:start+section['size']].rstrip(b'\0')
    output.write_bytes(data[:start] + select_armcpu(xml) + data[start+len(xml):])
    return output
