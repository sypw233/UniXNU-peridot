#!/usr/bin/env python3
"""Exercise the actual frontend cache configuration before device creation."""
from pathlib import Path
import subprocess
import tempfile
s=(Path(__file__).resolve().parents[1]/'NativeBridgeMetalFrontend.mm').read_text()
a=s.index('extern "C" bool native_bridge_metal_system_cache(')
b=s.index('\nextern "C" id native_bridge_metal_open(',a)
peer=r'''
#include <string>
#include <cstdint>
#include <cassert>
#include <cstdio>
static void *gDeviceObject=nullptr;
static unsigned gSystemCacheState;
static std::string gSystemCacheText;
static bool readable=false,accepted=true;
static const char *layer=nullptr;
static void nmb_cache_readable_by_all(bool value){readable=value;}
static bool nmb_system_cache_open(const char *path,const uint32_t *,unsigned){layer=path;return accepted;}
static const char *nmb_last_error(){return "refused";}
'''
main=r'''
int main() {
 uint32_t owner=501;
 assert(native_bridge_metal_system_cache("worker",&owner,1,true));
 assert(readable && std::string(layer)=="worker");
 assert(native_bridge_metal_system_cache(nullptr,nullptr,0,true));assert(readable && !layer);
 assert(native_bridge_metal_system_cache("global",&owner,1,false));assert(!readable && std::string(layer)=="global");
 accepted=false;assert(!native_bridge_metal_system_cache("bad",&owner,1,true));assert(readable && gSystemCacheState==3);
 gDeviceObject=(void *)1;assert(!native_bridge_metal_system_cache(nullptr,nullptr,0,false));assert(readable);
 puts("PASS: simultaneous cache writer/worker reader, reader-only apps, refusal and device-open guard");
}
'''
with tempfile.TemporaryDirectory(prefix='nmb-system-cache-') as tmp:
 p=Path(tmp)/'config.cpp';p.write_text(peer+s[a:b]+main)
 exe=Path(tmp)/'config'
 subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror',str(p),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
