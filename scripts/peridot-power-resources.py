"""Read-only peridot power resources. No register accesses or frequency votes."""
import argparse
import json
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DTS = '/sys/firmware/devicetree/base/'
EPSS = 'soc/qcom,cpufreq-hw/'


def collect(read):
    def prop(node):
        return read(DTS + node)

    def cells(node):
        data = prop(node)
        return struct.unpack(f'>{len(data)//4}I', data)

    def strings(node):
        return prop(node).rstrip(b'\0').decode().split('\0')

    def windows(node):
        words = cells(node + 'reg')
        return {name: [hex(base), size] for name, (base, size) in zip(
            strings(node + 'reg-names'), zip(words[::2], words[1::2], strict=True), strict=True)}

    if strings(EPSS + 'compatible') != ['qcom,cpufreq-epss'] or cells(EPSS + '#freq-domain-cells') != (1,):
        raise ValueError('Unexpected CPU frequency controller')
    handle, = cells(EPSS + 'phandle')
    registers = windows(EPSS)
    irqs = cells(EPSS + 'interrupts')
    names = strings(EPSS + 'interrupt-names')
    if len(irqs) != 3 * len(registers) or len(names) != len(registers):
        raise ValueError('EPSS interrupt count')
    groups = [[] for _ in registers]
    for cpu in range(8):
        affinity = cpu << 8
        path = f'cpus/cpu@{affinity:x}/'
        ref, domain = cells(path + 'qcom,freq-domain')
        if ref != handle or cells(path + 'reg') != (0, affinity) or domain >= len(groups):
            raise ValueError(f'CPU {cpu} affinity or frequency domain')
        groups[domain].append(cpu)
    domains = []
    for index, cpus in enumerate(groups):
        policy = f'/sys/devices/system/cpu/cpufreq/policy{min(cpus)}/'
        if read(policy + 'scaling_driver').strip() != b'qcom-cpufreq-hw' or list(map(int, read(policy + 'related_cpus').split())) != cpus:
            raise ValueError(f'CPU policy mismatch for {cpus}')
        if names[index] != f'dcvsh{index}_int':
            raise ValueError('Unexpected EPSS interrupt order')
        domains.append(dict(cpus=cpus, reg=registers[f'freq-domain{index}'],
                            interrupt_cells=list(irqs[3*index:3*index+3])))
    apps = 'soc/rsc@17a00000/'
    if strings(apps + 'label') != ['apps_rsc'] or 'qcom,rpmh-rsc' not in strings(apps + 'compatible'):
        raise ValueError('Unexpected RPMh application controller')
    return dict(epss=domains, clocks=strings(EPSS + 'clock-names'), apps_rsc=windows(apps))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--serial', required=True)
    args = parser.parse_args()
    adb = ['adb', '-s', args.serial, 'exec-out']
    if subprocess.check_output(adb + ['getprop', 'ro.product.device'], timeout=10).strip() != b'peridot':
        raise SystemExit('Expected peridot')
    result = collect(lambda path: subprocess.check_output(adb + ['cat', path], timeout=10))
    print(json.dumps(result, indent=2))
    if result != json.loads((ROOT / 'tests/peridot/power-resources.json').read_bytes()):
        raise SystemExit('Unexpected peridot power resources')
