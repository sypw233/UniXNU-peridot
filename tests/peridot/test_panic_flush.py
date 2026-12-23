"""Execute the actual panic-flush function with simulated log I/O."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
COMPILER = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')

PRELUDE = r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "PeridotUfsSnapshot.h"
'''

HARNESS = r'''
static struct boot_log_header original, published;
static struct boot_log_header *volatile boot_log_live;
static uint8_t buffer[LogMsgBlocks * LogBlock];
static uint8_t *boot_log_panic_buffer;
static char boot_progress_ext[8][48];
static char boot_progress_panic_text[2048] = "test panic";
static int scenario, writes, syncs;
static uint32_t copy_msgbuf(void *out) {
  memset(out, 0, sizeof buffer);
  memcpy(out, "kernel log\n", 11);
  return 11;
}
static int native_ufs_log_panic(void) { return scenario != 6; }
static int native_ufs_log_sync(void) { ++syncs; return 1; }
void boot_log_panic_flush(void);
static int native_ufs_log_write(uint64_t first, uint32_t blocks, const void *data) {
  ++writes;
  if (writes == 1) {
    assert(first == LogMsgFirst && blocks == LogMsgBlocks);
    assert(strstr(data, "kernel log\n"));
    assert(strstr(data, "[panic] test panic"));
    assert(strstr(data, "[user-record] kind=1 pc=1234"));
    if (scenario == 1) return PERIDOT_UFS_IO_ERROR;
    if (scenario == 2) return PERIDOT_UFS_IO_BUSY;
    if (scenario == 7) boot_log_panic_flush();
  } else {
    assert(writes == 2);
    assert(first == 0 && blocks == 1);
    memcpy(&published, data, sizeof published);
    assert(published.state == 5 && published.rounds == 8);
    assert(published.msg_bytes > 11 && published.msg_bytes <= sizeof buffer);
    if (scenario == 3) return PERIDOT_UFS_IO_ERROR;
    if (scenario == 4) return PERIDOT_UFS_IO_BUSY;
  }
  return PERIDOT_UFS_IO_OK;
}
'''

MAIN = r'''
int main(int argc, char **argv) {
  assert(argc == 2);
  scenario = atoi(argv[1]);
  original.rounds = 7; original.state = 2; original.msg_bytes = 11;
  boot_log_live = scenario == 5 ? NULL : &original;
  boot_log_panic_buffer = scenario == 8 ? NULL : buffer;
  uint64_t pc = 0x1234; uint32_t kind = 1;
  memcpy((char *)boot_progress_ext + 0x100, &pc, sizeof pc);
  memcpy((char *)boot_progress_ext + 0x120, &kind, sizeof kind);
  boot_log_panic_flush();
  if (scenario == 5 || scenario == 6 || scenario == 8) {
    assert(writes == 0 && syncs == 0);
  } else {
    assert(writes == ((scenario == 1 || scenario == 2) ? 1 : 2));
    assert(syncs == ((scenario == 0 || scenario == 7) ? 1 : 0));
    const int previous = writes;
    boot_log_panic_flush();
    assert(writes == previous);
  }
  assert(original.rounds == 7 && original.state == 2 && original.msg_bytes == 11);
  return 0;
}
'''


@unittest.skipUnless(COMPILER, 'A host C compiler is required')
class PanicFlushTest(unittest.TestCase):
    def test_real_function_with_success_busy_error_and_reentry(self):
        source = (ROOT / 'package/BootLog.c').read_text()
        header = re.search(r'struct boot_log_header \{.*?\n\};', source, re.S).group()
        constants = re.search(r'enum \{LogBlock =.*?\};', source, re.S).group()
        begin = source.index('void boot_log_panic_flush(void) {')
        end = source.index('\n// Called by the board page', begin)
        implementation = source[begin:end]
        with tempfile.TemporaryDirectory() as temporary:
            directory = Path(temporary)
            code = directory / 'panic-flush.c'
            code.write_text(PRELUDE + constants + header + HARNESS + implementation + MAIN)
            executable = directory / ('panic-flush.exe' if os.name == 'nt' else 'panic-flush')
            subprocess.run([COMPILER, '-std=c11', '-O1', '-I', str(ROOT / 'package'),
                            str(code), '-o', str(executable)], check=True, capture_output=True)
            for scenario in range(9):
                with self.subTest(scenario=scenario):
                    subprocess.run([str(executable), str(scenario)], check=True, capture_output=True)


if __name__ == '__main__':
    unittest.main()
