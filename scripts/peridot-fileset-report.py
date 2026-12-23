"""Group unresolved fileset targets by consumer, preserving data vs stub distinctions."""
import csv
import json
from pathlib import Path
import sys


def summarize(report):
    early = {'com.apple.security.Image4', 'com.apple.security.AppleImage4',
             'com.apple.driver.AppleMobileFileIntegrity'}
    for kind in ('missing', 'stubbed'):
        targets = {}
        for consumer, counts in report[kind].items():
            for address, count in counts.items():
                targets.setdefault(address, {})[consumer] = count
        def priority(address):
            users = targets[address]
            return (-len(early.intersection(users)), -len(users), -sum(users.values()), address)
        for address in sorted(targets, key=priority):
            users = targets[address]
            yield (kind, address, sum(users.values()), len(users),
                   ','.join(sorted(early.intersection(users))), ','.join(sorted(users)))


if __name__ == '__main__':
    path = Path(sys.argv[1])
    report = json.loads(path.read_text())
    rows = list(summarize(report))
    if sum(row[2] for row in rows if row[0] == 'missing') != report['statistics'].get('closure_pointers_unmapped', 0):
        raise SystemExit('Incomplete fileset report')
    with path.with_suffix('.unresolved.csv').open('w', newline='') as out:
        writer = csv.writer(out)
        writer.writerow(('kind', 'target', 'references', 'consumers', 'early_security', 'all_consumers'))
        writer.writerows(rows)
    for kind in ('missing', 'stubbed'):
        group = [row for row in rows if row[0] == kind]
        print(kind, len(group), 'distinct targets,', sum(bool(row[4]) for row in group), 'used by Image4 or AMFI')
