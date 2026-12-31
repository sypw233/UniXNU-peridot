"""Emit a coalesced kernel collection using per-segment native relocation."""
from collections import defaultdict
import hashlib
import hmac
import struct

from fileset_emit import (Emit, ChainReader, decode, chain_word, PAGE, MASK64,
                          LC_SEGMENT_64, LC_SYMTAB, LC_DYLD_CHAINED_FIXUPS,
                          LC_FILESET_ENTRY, LC_UNIXTHREAD, MH_DYLIB_IN_CACHE)
from fileset_layout import Layout, relocate_native, relocate_original_stubs, encode_uleb, align
from kc_image import Image, scan, signed
from fileset_emit import inline_data_ranges, inside


class SegmentedEmit(Emit):
    site_pairs = {}

    def rebind(self, target, site):
        if not self.mapped(target):
            return target
        # A reviewed site binding wins over the target's pairing (one consumer needs a different native object).
        native = self.site_pairs.get(site) if self.site_pairs else None
        if native is None:
            native = self.pairs.get(target)
        if native is None and self.stub is not None and target in self.old_starts:
            # A kernel function this kernel does not have: the stub reports the call site.
            self.stubbed[self.owner(site)][target] += 1
            native = self.stub
        if native is None:
            self.missing[self.owner(site)][target] += 1
            return None
        return self.layout.translate(native)

    def place_kernel(self):
        self.layout = Layout(self.cache, self.native, self.closure, page_size=getattr(self, 'page_size', None))
        self.report['page_size'] = self.layout.page_size
        self.report['segment_layout'] = self.layout.describe()
        self.fileoff = self.layout.placements['__TEXT'] - self.cache.base
        self.data.extend(bytes(self.layout.size - len(self.data)))
        ro = getattr(self.layout, 'text_rodata', None)
        for segment in self.native.segments:
            if not segment['size']:
                continue
            at = self.layout.placements[segment['name']] - self.cache.base
            span = self.layout.span(segment['name'])   # __TEXT stops below the next retained segment
            self.data[at:at + span] = bytes(span)
            if ro is not None and segment['name'] == '__TEXT':
                hdr_len = min(ro['header_end'], segment['filesize'], span)
                self.data[at:at + hdr_len] = self.native.data[segment['fileoff']:segment['fileoff'] + hdr_len]
                ro_at = ro['fileoff']
                self.data[ro_at:ro_at + ro['filesize']] = bytes(ro['filesize'])
                dst = ro_at + ro['copy_off']
                self.data[dst:dst + ro['copy_len']] = self.native.data[ro['old_fileoff']:ro['old_fileoff'] + ro['copy_len']]
            else:
                source, size = segment['fileoff'], min(segment['filesize'], span)
                self.data[at:at + size] = self.native.data[source:source + size]
        old_info = next(s for s in self.cache.segments if s['name'] == '__PRELINK_INFO')
        new_info = self.layout.roots['__PRELINK_INFO']
        self.data[new_info['fileoff']:new_info['fileoff'] + new_info['filesize']] = \
            self.cache.data[old_info['fileoff']:old_info['fileoff'] + old_info['filesize']]
        self.table_cursor = self.layout.table_begin

    def append_table(self, blob):
        at = align(self.table_cursor, 16)
        if at + len(blob) > self.layout.table_end:
            raise ValueError('Derived linkedit reservation is insufficient')
        self.data[at:at + len(blob)] = blob
        self.table_cursor = at + len(blob)
        return at

    def rewrite_native_chains(self):
        self.native_pointers, counts = relocate_native(self.data, self.layout)
        self.bind_peridot_power()
        self.bind_peridot_display()
        self.bind_peridot_hid()
        self.original_branches = relocate_original_stubs(self.data, self.layout)
        self.report['native_original_branches_rebound'] = len(self.original_branches)
        self.report['native_split_relocations'] = dict(counts)
        self.report['native_chain_sites'] = len(self.native_pointers)

    def bind_peridot_power(self):
        # Unlike a flat slide, the final __TEXT_EXEC placement is determined
        # only after all native archives have been linked. Resolve forward
        # imports here, before encoding the collection's authenticated chains.
        if b'__ZTV12PeridotPower\0' not in self.native.data:
            return
        symbols = {name: self.layout.translate(pc) for pc, names in self.native.symbols().items()
                   for name in names if name in ('__ZTV12PeridotPower', '__ZN9ApplePMGRC2EPK11OSMetaClass',
                                                 '__ZN9ApplePMGRD2Ev', '_peridot_pmgr_nub_create')}
        owner = 'com.apple.driver.ApplePMGR'
        donors = (
            {
                'name': 'D17AP',
                'vtable': 0xfffffff007e85af8,
                'ctor': 0xfffffff008f2867c,
                'dtor': 0xfffffff008f2884c,
                'nub_create': 0xfffffff008f7a928,
                'inherited': {266: 0xfffffff008f68a3c, 280: 0xfffffff008f68a98, 281: 0xfffffff008f68aa4},
            },
            {
                'name': 'V57AP',
                'vtable': 0xfffffff008138b78,
                'ctor': 0xfffffff00928503c,
                'dtor': 0xfffffff00928520c,
                'nub_create': 0xfffffff0092d72e8,
                'inherited': {266: 0xfffffff0092c53fc, 280: 0xfffffff0092c5458, 281: 0xfffffff0092c5464},
            },
        )
        donor = next((d for d in donors if self.in_closure(d['nub_create']) and self.owner(d['nub_create']) == owner), None)
        if donor is None:
            raise ValueError('PeridotPower needs the D17AP or V57AP 24A446 ApplePMGR image')
        driver = Image(self.cache.data, self.cache.entries[owner][1])
        starts = set(driver.function_starts())
        for name, target in [('__ZN9ApplePMGRC2EPK11OSMetaClass', donor['ctor']),
                             ('__ZN9ApplePMGRD2Ev', donor['dtor']),
                             ('_peridot_pmgr_nub_create', donor['nub_create'])]:
            address = symbols[name]
            at = address - self.cache.base
            delta = target - address - 4
            if (self.data[at:at+8] != bytes.fromhex('5f2403d5200020d4') or target not in starts or
                    delta % 4 or not -(1 << 27) <= delta < 1 << 27):
                raise ValueError(f'Unexpected PeridotPower import {name}')
            struct.pack_into('<I', self.data, at+4, 0x14000000 | ((delta >> 2) & 0x3ffffff))
        original = self.cache.fixups()
        table = symbols['__ZTV12PeridotPower'] + 16
        inherited = donor['inherited']
        if table + 439 * 8 in self.native_pointers:
            raise ValueError('Unexpected PeridotPower vtable size')
        for index in range(439):
            site = table + index * 8
            target, auth, key, diversity, addrdiv = self.native_pointers[site]
            old = original[donor['vtable'] + 16 + index * 8]
            if (auth, key, addrdiv) != (1, 0, 1) or (index < 177 and diversity != old[3]):
                raise ValueError(f'PeridotPower inherited slot mismatch at {index}')
            if index in inherited:
                if old[0] != inherited[index] or old[0] not in starts:
                    raise ValueError(f'Unexpected ApplePMGR method {index}')
                target = old[0]
            # The C++ compiler knows the public IOPMGR methods. Private
            # extension slots use the original declaring class's ABI metadata.
            self.native_pointers[site] = (target,) + old[1:]
        self.report['peridot_power_donor'] = donor['name']
        self.report['peridot_power_slots'] = 439
        self.report['peridot_power_imports'] = len(inherited) + 3

    def bind_peridot_display(self):
        if b'__ZTV19NativeLegacyDisplay\0' not in self.native.data:
            return
        names = {name: pc for pc, aliases in self.native.symbols().items() for name in aliases}
        table = self.layout.translate(names['__ZTV19NativeLegacyDisplay']) + 16
        original = self.cache.fixups()
        donors = (
            {'name': 'D17AP', 'base': 0xfffffff008023970, 'meta': 0xfffffff00af0c258, 'getter': 0xfffffff009a8c034, 'original_stubs': False},
            {'name': 'V57AP', 'base': 0xfffffff008333ee0, 'meta': 0xfffffff00b980eb8, 'getter': 0xfffffff00a186f74, 'original_stubs': True},
        )
        donor = None
        for cand in donors:
            entry = original.get(cand['base'] + 7 * 8)
            if entry and entry[0] == cand['getter'] and scan(self.cache.read(entry[0], 16), entry[0])[1] == [(entry[0] + 8, cand['meta'], 'add')]:
                donor = cand
                break
        if donor is None:
            raise ValueError('Unexpected D17AP/V57AP Legacy framebuffer class')
        base, meta = donor['base'], donor['meta']
        drivers = ('com.apple.iokit.IOMobileGraphicsFamily', 'com.apple.iokit.IOSurface')
        starts = {key: set(Image(self.cache.data, self.cache.entries[key][1]).function_starts())
                  for key in drivers}
        imports = {}
        if donor['original_stubs']:
            # V57AP uses BTI/B `.original` adapter stubs retargeted by relocate_original_stubs().
            abs_syms = self.native.absolute_symbols()
            for sym_name, target in abs_syms.items():
                if not sym_name.endswith('.original'):
                    continue
                base_name = sym_name[:-len('.original')]
                if not ('25IOMobileFramebufferLegacy' in base_name or base_name.startswith('_native_legacy_')):
                    continue
                pc = names.get(base_name)
                if pc is None or (self.native.section(pc) or {}).get('name') != '__text':
                    continue
                site = self.layout.translate(pc)
                owner = drivers[int(base_name.startswith('_native_legacy_surface_'))]
                if target not in starts[owner] or not self.in_closure(target) or self.owner(target) != owner:
                    raise ValueError(f'Invalid Legacy display import {base_name} -> {target:#x}')
                imports[site] = target
        else:
            for name, pc in names.items():
                if not ('25IOMobileFramebufferLegacy' in name or name.startswith('_native_legacy_')):
                    continue
                if (self.native.section(pc) or {}).get('name') != '__text':
                    continue
                code = self.native.read(pc, 12)
                if code[:8] != bytes.fromhex('5f2403d5200020d4'):
                    continue
                site = self.layout.translate(pc)
                target = 0xfffffff000000000 + int.from_bytes(code[8:], 'little')
                owner = drivers[int(name.startswith('_native_legacy_surface_'))]
                delta = target - site - 4
                if (target not in starts[owner] or not self.in_closure(target) or self.owner(target) != owner
                        or delta % 4 or not -(1 << 27) <= delta < 1 << 27):
                    raise ValueError(f'Invalid Legacy display import {name} -> {target:#x}')
                struct.pack_into('<I', self.data, site + 4 - self.cache.base,
                                 0x14000000 | ((delta >> 2) & 0x3ffffff))
                imports[site] = target
        inherited = 0
        # The imported iPadOS fixture records the pure-virtual vtable entry's
        # own diversity. Original callers authenticate these overridden slots
        # with different strings, so the owned vtable must carry the caller's
        # PAC value rather than the __cxa_pure_virtual entry's value.
        caller_diversity = {214: 0xb486, 216: 0xbd70, 257: 0x358b}
        for i in range(379):
            new = self.native_pointers[table + 8*i]
            old = original[base + 8*i]
            expected_diversity = caller_diversity.get(i, old[3])
            if (new[1], new[2], new[4]) != (old[1], old[2], old[4]) or new[3] != expected_diversity:
                raise ValueError(f'Legacy display slot {i} differs from the original ABI')
            if new[0] in imports and imports[new[0]] != old[0]:
                raise ValueError(f'Legacy display slot {i} differs from the original ABI')
            inherited += new[0] in imports
        if not donor['original_stubs']:
            if (len(imports), inherited) not in ((213, 201), (212, 200), (218, 200)) or table + 379*8 in self.native_pointers:
                raise ValueError('Rebuild the D17AP Legacy display archive for segmented prelink')
        else:
            if not imports or not inherited or table + 379*8 in self.native_pointers:
                raise ValueError('Rebuild the V57AP Legacy display archive for segmented prelink')

        # ld emits absolute imports without chained fixups. Only the two GOT
        # entries and the derived class superClass reference are data imports.
        got, = [s for s in self.native.sections if s['name'] == '__got']
        refs = {names['__ZN19NativeLegacyDisplay10superClassE']: meta}
        for target in (meta, base - 16):
            word = struct.pack('<Q', target)
            blob = self.native.read(got['va'], got['size'])
            if blob.count(word) != 1 or blob.index(word) % 8:
                raise ValueError(f'Unexpected Legacy display GOT target {target:#x}')
            refs[got['va'] + blob.index(word)] = target
        for pc, target in refs.items():
            site = self.layout.translate(pc)
            if (site in self.native_pointers or not self.in_closure(target) or
                    self.native.read(pc, 8) != struct.pack('<Q', target)):
                raise ValueError(f'Unexpected Legacy display data import {pc:#x}')
            self.native_pointers[site] = (target, 0, 0, 0, 0)
        self.report['peridot_display_donor'] = donor['name']
        self.report['peridot_display_imports'] = len(imports)
        self.report['peridot_display_data'] = len(refs)
        self.report['peridot_display_slots'] = 379

    def bind_peridot_hid(self):
        if b'__ZTV14NativeHidInput\0' not in self.native.data:
            return
        names = {name: pc for pc, aliases in self.native.symbols().items() for name in aliases}
        table = self.layout.translate(names['__ZTV14NativeHidInput']) + 16
        original = self.cache.fixups()
        donors = (
            {'name': 'D17AP', 'base': 0xfffffff008004020, 'meta': 0xfffffff00af03d80, 'original_stubs': False},
            {'name': 'V57AP', 'base': 0xfffffff008314590, 'meta': 0xfffffff00b9789e0, 'original_stubs': True},
        )
        owner = 'com.apple.iokit.IOHIDFamily'
        donor = next((d for d in donors if d['base'] in original and self.in_closure(d['meta']) and self.owner(d['meta']) == owner), None)
        if donor is None:
            raise ValueError('Unexpected D17AP/V57AP IOHIDDevice class')
        base, meta = donor['base'], donor['meta']
        starts = set(Image(self.cache.data, self.cache.entries[owner][1]).function_starts())
        imports = {}
        if donor['original_stubs']:
            abs_syms = self.native.absolute_symbols()
            for sym_name, target in abs_syms.items():
                if not sym_name.endswith('.original'):
                    continue
                base_name = sym_name[:-len('.original')]
                if '11IOHIDDevice' not in base_name:
                    continue
                pc = names.get(base_name)
                if pc is None or (self.native.section(pc) or {}).get('name') != '__text':
                    continue
                site = self.layout.translate(pc)
                if target not in starts or not self.in_closure(target) or self.owner(target) != owner:
                    raise ValueError(f'Invalid HID import {base_name} -> {target:#x}')
                imports[site] = target
        else:
            for name, pc in names.items():
                if '11IOHIDDevice' not in name:
                    continue
                if (self.native.section(pc) or {}).get('name') != '__text':
                    continue
                code = self.native.read(pc, 12)
                if code[:8] != bytes.fromhex('5f2403d5200020d4'):
                    continue
                site = self.layout.translate(pc)
                target = 0xfffffff000000000 + int.from_bytes(code[8:], 'little')
                delta = target - site - 4
                if (target not in starts or not self.in_closure(target) or self.owner(target) != owner
                        or delta % 4 or not -(1 << 27) <= delta < 1 << 27):
                    raise ValueError(f'Invalid HID import {name} -> {target:#x}')
                struct.pack_into('<I', self.data, site + 4 - self.cache.base,
                                 0x14000000 | ((delta >> 2) & 0x3ffffff))
                imports[site] = target
        # The donor calls inherited methods through the sensor vtable too.
        # Preserve native overrides and use the same ABI as NativeHidInput.
        tables = [table]
        if '__ZTV16PeridotSensorHid' in names:
            tables.append(self.layout.translate(names['__ZTV16PeridotSensorHid']) + 16)
        for hid_table in tables:
            for i in range(207):
                new = self.native_pointers[hid_table + 8*i]
                old = original[base + 8*i]
                if (new[1], new[2], new[4]) != (old[1], old[2], old[4]):
                    raise ValueError(f'HID slot {i} auth differs from original ABI')
                # Use original slot PAC diversity for all slots (including opaque/pure virtual slots).
                self.native_pointers[hid_table + 8*i] = (new[0], old[1], old[2], old[3], old[4])
                if new[0] in imports and imports[new[0]] != old[0]:
                    raise ValueError(f'HID slot {i} target differs from original ABI')
        got, = [s for s in self.native.sections if s['name'] == '__got']
        refs = {names['__ZN14NativeHidInput10superClassE']: meta}
        for target in (meta, base - 16):
            word = struct.pack('<Q', target)
            blob = self.native.read(got['va'], got['size'])
            if blob.count(word) != 1 or blob.index(word) % 8:
                raise ValueError(f'Unexpected HID GOT target {target:#x}')
            refs[got['va'] + blob.index(word)] = target
        for pc, target in refs.items():
            site = self.layout.translate(pc)
            if (site in self.native_pointers or not self.in_closure(target) or
                    self.native.read(pc, 8) != struct.pack('<Q', target)):
                raise ValueError(f'Unexpected HID data import {pc:#x}')
            self.native_pointers[site] = (target, 0, 0, 0, 0)
        self.report['peridot_hid_donor'] = donor['name']
        self.report['peridot_hid_imports'] = len(imports)
        self.report['peridot_hid_data'] = len(refs)
        self.report['peridot_hid_slots'] = 207

    def rebuild_linkedit(self):
        # Read original chains before any native bytes were placed in vacated
        # pages: a chain can span old-kernel, removed-kext and retained-kext sites.
        reader = ChainReader(self.cache.data, self.cache)
        pointers = dict(self.native_pointers)
        for segment in self.cache.segments:
            for page, sites in reader.pages(segment['name']).items():
                for offset, value in sites:
                    site = segment['va'] + page * PAGE + offset
                    if self.mapped(site):
                        self.report['old_kernel_sites_dropped'] += 1
                        continue
                    if not self.in_closure(site):
                        self.report['unselected_chain_sites_dropped'] += 1
                        continue
                    target_offset, auth, key, diversity, addrdiv, _ = decode(value)
                    target = self.cache.base + target_offset
                    if self.mapped(target):
                        rebound = self.rebind(target, site)
                        if rebound is None:
                            self.report['closure_pointers_unmapped'] += 1
                        else:
                            target = rebound
                            self.report['kext_pointers_rebound'] += 1
                    if site in pointers:
                        raise ValueError('Native and kext fixup sites overlap')
                    pointers[site] = (target, auth, key, diversity, addrdiv)
                    self.report['kext_chain_sites_kept'] += 1
        order = list(self.layout.roots.values())
        blob = bytearray(4 + 4 * len(order))
        struct.pack_into('<I', blob, 0, len(order))
        grouped = defaultdict(lambda: defaultdict(list))
        for site, pointer in sorted(pointers.items()):
            matches = [i for i, s in enumerate(order) if s['va'] <= site and site + 8 <= s['va'] + s['filesize']]
            if len(matches) != 1 or site % 4:
                raise ValueError(f'Fixup is not within one root mapping: {site:#x}')
            index = matches[0]
            relative = site - order[index]['va']
            grouped[index][relative // PAGE].append((relative % PAGE, pointer))
        for index, pages in grouped.items():
            count = max(pages) + 1
            if count > 65535:
                raise ValueError('Too many chained-fixup pages')
            piece = bytearray(struct.pack('<IHHQIH', 22 + count*2, PAGE, 8,
                                         order[index]['va'] - self.cache.base, 0, count))
            piece.extend(b'\xff\xff' * count)
            for page, sites in pages.items():
                struct.pack_into('<H', piece, 22 + page*2, sites[0][0])
                for n, (offset, pointer) in enumerate(sites):
                    target, auth, key, diversity, addrdiv = pointer
                    step = (sites[n+1][0]-offset)//4 if n+1 < len(sites) else 0
                    word = chain_word(auth, key, diversity, addrdiv, target-self.cache.base, step)
                    struct.pack_into('<Q', self.data, order[index]['fileoff']+page*PAGE+offset, word)
            struct.pack_into('<I', blob, 4 + index*4, len(blob))
            blob.extend(piece)
        blob = struct.pack('<7I', 0, 28, 28, 28, 0, 1, 0) + blob
        self.fixups_at, self.fixups_size = self.append_table(blob), len(blob)
        previous, starts = self.layout.placements['__TEXT'], bytearray()
        for address in sorted(self.layout.translate(a) for a in self.native.function_starts()):
            starts.extend(encode_uleb(address - previous))
            previous = address
        starts.append(0)
        self.starts_at, self.starts_size = self.append_table(starts), len(starts)

    def rewrite_branches(self):
        """Rewrite selected executable entries using explicit ADRP provenance."""
        for name, (_, entry_at) in self.cache.entries.items():
            if name == 'com.apple.kernel' or self.closure is not None and name not in self.closure:
                continue
            for segment in Image(self.cache.data, entry_at).segments:
                if segment['name'] != '__TEXT_EXEC' or not segment['filesize']:
                    continue
                blob = self.cache.data[segment['fileoff']:segment['fileoff']+segment['filesize']]
                pools = inline_data_ranges(blob)
                self.report['inline_data_pools_preserved'] += len(pools)
                self.report['inline_data_bytes_preserved'] += sum(e-b for b,e in pools)
                begin = 0
                calls, refs = [], []
                for end, next_begin in pools + [(len(blob), len(blob))]:
                    chunk_calls, chunk_refs, _ = scan(blob[begin:end], segment['va']+begin, with_origins=True)
                    calls.extend(chunk_calls)
                    refs.extend(chunk_refs)
                    begin = next_begin
                for pc, target, _ in calls:
                    if not self.mapped(target):
                        continue
                    rebound = self.rebind(target, pc)
                    if rebound is None:
                        self.report['closure_branches_unmapped'] += 1
                        continue
                    displacement = rebound-pc
                    if displacement % 4 or not -(1 << 27) <= displacement < 1 << 27:
                        raise ValueError(f'Kext branch out of range at {pc:#x}')
                    at = segment['fileoff']+pc-segment['va']
                    word, = struct.unpack_from('<I', self.data, at)
                    struct.pack_into('<I', self.data, at, (word & 0xfc000000) | ((displacement>>2) & 0x3ffffff))
                    self.report['branches_rebound'] += 1
                groups = defaultdict(list)
                producers = set()
                for pc, target, kind, producer, scale in refs:
                    if producer is not None:
                        producers.add(producer)
                        groups[producer].append((pc,target,kind,scale))
                        continue
                    if not self.mapped(target):
                        continue
                    rebound = self.rebind(target,pc)
                    if rebound is None:
                        self.report['closure_adr_unmapped'] += 1
                        continue
                    immediate = rebound-pc
                    if not -(1 << 20) <= immediate < 1 << 20:
                        raise ValueError(f'Kext ADR out of range at {pc:#x}')
                    at = segment['fileoff']+pc-segment['va']
                    word, = struct.unpack_from('<I', self.data, at)
                    struct.pack_into('<I', self.data, at, (word & 0x9f00001f) |
                                     (((immediate>>2)&0x7ffff)<<5) | ((immediate&3)<<29))
                    self.report['adr_rebound'] += 1
                for producer, uses in groups.items():
                    rewritten = []
                    for pc,target,kind,scale in uses:
                        rebound = self.rebind(target,pc)
                        if rebound is None:
                            self.report['closure_adrp_unmapped'] += 1
                            continue
                        if self.mapped(target):
                            if kind == 'add' and scale:
                                raise ValueError('Shifted ADD cannot be rewritten as a low page offset')
                            if rebound % (1 << scale):
                                raise ValueError('Relocated load/store target is not aligned')
                        rewritten.append((pc,rebound,kind,scale,target))
                    if len(rewritten) != len(uses) or not any(self.mapped(t) for _,_,_,_,t in rewritten):
                        continue
                    pages = {target & ~4095 for _,target,_,_,_ in rewritten}
                    if len(pages) != 1:
                        raise ValueError(f'ADRP consumers require different pages at {producer:#x}')
                    for pc,target,kind,scale,old_target in rewritten:
                        self.patch_adrp_pair(segment,producer-segment['va'],pc-segment['va'],target,scale)
                # An ADRP into the old kernel without a proven consumer cannot
                # be silently left pointing at discarded code or data.
                for offset in range(0,len(blob)-3,4):
                    if inside(pools,offset):
                        continue
                    word, = struct.unpack_from('<I',blob,offset)
                    pc = segment['va']+offset
                    if word & 0x9f000000 != 0x90000000 or pc in producers:
                        continue
                    immediate = signed(((word>>5)&0x7ffff)<<2 | ((word>>29)&3),21)
                    page = (pc & ~4095)+(immediate<<12)
                    if self.mapped(page):
                        self.missing[name][page] += 1
                        self.report['unproven_kernel_page_references'] += 1

    def patch_entry_header(self):
        rebuilt = []
        section_index = 0
        ro = getattr(self.layout, 'text_rodata', None)
        for command, offset, length in self.native.commands:
            blob = bytearray(self.native.data[offset:offset+length])
            if command in (LC_DYLD_CHAINED_FIXUPS, 0x1d):
                continue
            if command == LC_SEGMENT_64:
                name = blob[8:24].rstrip(b'\0').decode()
                segment = self.layout.segment(name)
                address = self.layout.placements[name]
                struct.pack_into('<Q', blob, 24, address)
                struct.pack_into('<Q', blob, 40, address-self.cache.base if segment['filesize'] else 0)
                span = self.layout.span(name)
                if span < segment['size']:   # __TEXT mapped below the next retained segment: its command says what is mapped
                    struct.pack_into('<Q', blob, 32, span)
                    struct.pack_into('<Q', blob, 48, min(segment['filesize'], span))
                if name == '__LINKEDIT':
                    size = self.layout.table_end - (address-self.cache.base)
                    struct.pack_into('<Q', blob, 32, size)
                    struct.pack_into('<Q', blob, 48, size)
                count, = struct.unpack_from('<I', blob, 64)
                for index in range(count):
                    section_index += 1
                    s = 72 + index*80
                    struct.pack_into('<Q', blob, s+32, self.layout.section_address(section_index, 0, True))
                    for field in (48, 56):
                        value, = struct.unpack_from('<I', blob, s+field)
                        if value:
                            struct.pack_into('<I', blob, s+field, self.layout.file(value))
                if ro is not None and name == '__TEXT' and count:
                    # Keep the Mach-O header in __TEXT (nsects=0) and move relocated read-only
                    # section_64 entries into an inner __NATIVE_RODATA segment so Mach-O tools
                    # (llvm-nm, nm, otool) never see sections extending past __TEXT's shrunk span.
                    moved_secs = bytes(blob[72:])
                    text_hdr = bytearray(blob[:72])
                    struct.pack_into('<I', text_hdr, 4, 72)
                    struct.pack_into('<I', text_hdr, 64, 0)
                    rebuilt.append(text_hdr)
                    ro_hdr = struct.pack('<II16sQQQQIIII', LC_SEGMENT_64, 72 + len(moved_secs),
                                         b'__NATIVE_RODATA'.ljust(16, b'\0'),
                                         ro['va'], ro['size'], ro['fileoff'], ro['filesize'],
                                         1, 1, count, 0)
                    rebuilt.append(bytearray(ro_hdr + moved_secs))
                    continue
            elif command == LC_SYMTAB:
                symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', blob, 8)
                at = self.layout.file(symoff, nsyms*16)
                struct.pack_into('<4I', blob, 8, at, nsyms, self.layout.file(stroff, strsize), strsize)
                for index in range(nsyms):
                    symbol = at + index*16
                    kind, ordinal = self.data[symbol+4:symbol+6]
                    if not kind & 0xe0 and kind & 0x0e == 0x0e:
                        value, = struct.unpack_from('<Q', self.data, symbol+8)
                        if not 1 <= ordinal <= len(self.native.sections):
                            raise ValueError('N_SECT symbol has invalid section ordinal')
                        section = self.native.sections[ordinal-1]
                        struct.pack_into('<Q', self.data, symbol+8,
                                         self.layout.section_address(ordinal, value-section['va'], True))
            elif command == 0x26:
                struct.pack_into('<II', blob, 8, self.starts_at, self.starts_size)
            elif command in (0x1e, 0x29, 0x2b, 0x2e, 0x80000033):
                value, size = struct.unpack_from('<II', blob, 8)
                if size:
                    struct.pack_into('<I', blob, 8, self.layout.file(value, size))
            elif command == 0xb:
                for field in (32, 40, 48, 56, 64, 72):
                    value, = struct.unpack_from('<I', blob, field)
                    if value:
                        struct.pack_into('<I', blob, field, self.layout.file(value))
            elif command in (0x22, 0x80000022):
                for field in (8, 16, 24, 32, 40):
                    value, size = struct.unpack_from('<II', blob, field)
                    if size:
                        struct.pack_into('<I', blob, field, self.layout.file(value, size))
            elif command == LC_UNIXTHREAD:
                pc, = struct.unpack_from('<Q', blob, 272)
                struct.pack_into('<Q', blob, 272, self.layout.translate(pc))
            rebuilt.append(blob)
        commands = b''.join(rebuilt)
        oldsize, = struct.unpack_from('<I', self.native.data, 20)
        available = max(oldsize, min(ro['split_off'], self.layout.span('__TEXT')) - 32) if ro is not None else oldsize
        if len(commands) > available:
            raise ValueError('Native load commands exceed available header space')
        write_len = max(oldsize, len(commands))
        self.data[self.fileoff+32:self.fileoff+32+write_len] = commands + bytes(write_len-len(commands))
        struct.pack_into('<II', self.data, self.fileoff+16, len(rebuilt), len(commands))
        root_sub, = struct.unpack_from('<I', self.data, 8)
        member_sub, = struct.unpack_from('<I', self.data, self.fileoff+8)
        if (root_sub & 0x00ffffff) == (member_sub & 0x00ffffff) == 2:
            struct.pack_into('<I', self.data, self.fileoff+8, root_sub)
        flags, = struct.unpack_from('<I', self.data, self.fileoff+24)
        struct.pack_into('<I', self.data, self.fileoff+24, flags | MH_DYLIB_IN_CACHE)
        # corecrypto authenticates the relocated __text bytes in a fileset.
        code = next(s for s in self.native.sections if s['segment'] == '__TEXT_EXEC' and s['name'] == '__text')
        seals = [s for s in self.native.sections if s['name'] == '__fips_hmacs']
        if len(seals) != 1 or seals[0]['size'] != 32:
            raise ValueError('Expected one 32-byte corecrypto HMAC field')
        code_at = self.layout.translate(code['va']) - self.cache.base
        digest = hmac.new(b'\0', self.data[code_at:code_at+code['size']], hashlib.sha256).digest()
        seal_at = self.layout.translate(seals[0]['va']) - self.cache.base
        self.data[seal_at:seal_at+32] = digest
        self.report['corecrypto_hmac_sha256'] = digest.hex()

    def seal_components(self):
        """Reseal original components whose FIPS HMAC covers __TEXT_EXEC,__text that branch rebinding changed.

        Only a field that matched the original bytes is rewritten; the new value is the same HMAC over the
        emitted bytes, which fipspost_get_hmac reads through MH_DYLIB_IN_CACHE (section address + slide).
        """
        sealed = {}
        for name, (_, entry_at) in self.cache.entries.items():
            if name == 'com.apple.kernel' or self.closure is not None and name not in self.closure:
                continue
            sections = Image(self.cache.data, entry_at).sections
            seals = [s for s in sections if s['name'] == '__fips_hmacs']
            if not seals:
                continue
            code = [s for s in sections if s['segment'] == '__TEXT_EXEC' and s['name'] == '__text']
            if len(seals) != 1 or seals[0]['size'] != 32 or len(code) != 1:
                raise ValueError(f'{name}: unexpected FIPS HMAC layout')
            code_at, seal_at = (self.cache.offset(code[0]['va'], code[0]['size']),
                                self.cache.offset(seals[0]['va'], 32))
            original = hmac.new(b'\0', self.cache.data[code_at:code_at + code[0]['size']], hashlib.sha256).digest()
            if original != self.cache.data[seal_at:seal_at + 32]:
                raise ValueError(f'{name}: original FIPS HMAC does not cover its __text')
            digest = hmac.new(b'\0', self.data[code_at:code_at + code[0]['size']], hashlib.sha256).digest()
            self.data[seal_at:seal_at + 32] = digest
            sealed[name] = digest.hex()
        self.report['component_hmacs'] = sealed

    def patch_headers(self):
        rebuilt = []
        native_pc = struct.unpack_from('<Q', self.native.data, self.native.command(LC_UNIXTHREAD)[0]+272)[0]
        for command, offset, length in self.cache.commands:
            blob = bytearray(self.cache.data[offset:offset+length])
            if command == LC_SEGMENT_64:
                name = blob[8:24].rstrip(b'\0').decode()
                if name not in self.layout.roots:
                    continue
                segment = self.layout.roots[name]
                old_address, = struct.unpack_from('<Q', blob, 24)
                struct.pack_into('<4Q', blob, 24, segment['va'], segment['size'], segment['fileoff'], segment['filesize'])
                count, = struct.unpack_from('<I', blob, 64)
                for index in range(count):
                    s = 72 + index*80
                    address, = struct.unpack_from('<Q', blob, s+32)
                    fileoff, = struct.unpack_from('<I', blob, s+48)
                    delta = segment['va'] - old_address
                    struct.pack_into('<Q', blob, s+32, address+delta)
                    if fileoff:
                        struct.pack_into('<I', blob, s+48, fileoff+delta)
            elif command == LC_DYLD_CHAINED_FIXUPS:
                struct.pack_into('<II', blob, 8, self.fixups_at, self.fixups_size)
            elif command == LC_FILESET_ENTRY:
                name_at, = struct.unpack_from('<I', blob, 24)
                name = blob[name_at:].split(b'\0',1)[0].decode()
                if name == 'com.apple.kernel':
                    struct.pack_into('<QQ', blob, 8, self.layout.placements['__TEXT'], self.fileoff)
                elif self.closure is not None and name not in self.closure:
                    self.report['unselected_entries_dropped'] += 1
                    continue
            elif command == LC_UNIXTHREAD:
                struct.pack_into('<Q', blob, 272, self.layout.translate(native_pc))
            elif command in (0x1d,):
                continue
            rebuilt.append(blob)
        original_names = {s['name'] for s in self.cache.segments}
        for name, segment in self.layout.roots.items():
            if name in original_names:
                continue
            if 'maxprot' in segment and 'initprot' in segment:
                maxprot, initprot = segment['maxprot'], segment['initprot']
            else:
                source = self.layout.segment('__DATA' if name == '__NATIVE_DATA' else name)
                maxprot, initprot = struct.unpack_from('<II', self.native.data, source['command_offset']+56)
            rebuilt.append(struct.pack('<II16sQQQQIIII', LC_SEGMENT_64, 72, name.encode().ljust(16,b'\0'),
                                       segment['va'], segment['size'], segment['fileoff'], segment['filesize'],
                                       maxprot, initprot, 0, 0))
        payload = b''.join(rebuilt)
        limit = self.layout.roots['__TEXT']['filesize']
        if len(payload)+32 > limit:
            raise ValueError('Root commands exceed header mapping')
        self.data[32:limit] = payload + bytes(limit-32-len(payload))
        struct.pack_into('<II', self.data, 16, len(rebuilt), len(payload))
        self.report['native_base'] = hex(self.layout.placements['__TEXT'])
        self.report['native_fileoff'] = hex(self.fileoff)
