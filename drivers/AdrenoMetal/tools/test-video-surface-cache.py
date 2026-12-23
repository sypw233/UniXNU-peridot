#!/usr/bin/env python3
"""Execute the actual frontend import function with cached video-surface peers.

Linux requires clang++ and libobjc. --source also runs the regression against a
previous frontend. The peers model retained mappings separately from use counts.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=Path(__file__).resolve().parents[1] / 'NativeBridgeMetalFrontend.mm')
args = parser.parse_args()
source = args.source.read_text()


def function(marker):
    start = source.index(marker)
    begin = source.index('{', start)
    depth = 1
    end = begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


functions = [function('static void releaseSurface(')]
if 'static void releaseVideoSurface(' in source:
    functions.append(function('static void releaseVideoSurface('))
functions.append(function('static NBBuffer *surfaceBuffer('))
peer = r'''
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <vector>
extern "C" id class_createInstance(Class, unsigned long);
#define nil ((id)0)
#define TARGET_OS_IOS 1
#define NBLOG(...) ((void)0)
#define MAX(a,b) ((a)>(b)?(a):(b))
using NSUInteger=unsigned long;
using BOOL=bool;
static constexpr uint64_t MTLResourceStorageModeShared=0;
struct Surface {uint32_t id,format;unsigned refs=1,uses=0;};
using IOSurfaceRef=Surface *;
static uint32_t IOSurfaceGetID(Surface *s){return s->id;}
static uint32_t IOSurfaceGetPixelFormat(Surface *s){return s->format;}
static void *CFRetain(Surface *s){++s->refs;return s;}
static void CFRelease(Surface *s){--s->refs;}
static void IOSurfaceIncrementUseCount(Surface *s){++s->uses;}
static void IOSurfaceDecrementUseCount(Surface *s){--s->uses;}
struct DetailSpan {template<class... T> DetailSpan(T...) {}};
struct NmbBuffer {void *base;uint64_t bytes;void (*release)(void *,void *,uint64_t);void *context;};
static void *gDevice=nullptr;
static bool gCountsSurfaceUse __attribute__((unused))=false;
static std::atomic<unsigned> gSurfaceImportsMade{},gSurfaceImportsReleased{};
static unsigned held=0;
static std::mutex gSurfaceImportLock;
static NSUInteger gSurfaceImportsPruned=64;
static NmbBuffer *nmb_buffer_new_no_copy_releasing(void *,void *base,uint64_t bytes,uint64_t,
        void (*release)(void *,void *,uint64_t),void *context){return new NmbBuffer{base,bytes,release,context};}
static void nmb_buffer_set_surface_seed_source(NmbBuffer *,uint32_t (*)(const void *),const void *){}
static uint32_t surfaceSeed(const void *){return 0;}
static void watchImportPressure(){}
__attribute__((objc_root_class))
@interface NBBuffer {Class isa;NmbBuffer *_handle;uint64_t _options;IOSurfaceRef _importedSurface;BOOL _recyclableSurface,_ownsSurfaceUse;}
+ (id)new;
@property NmbBuffer *handle;
@property uint64_t options;
@property IOSurfaceRef importedSurface;
@property BOOL recyclableSurface;
@property BOOL ownsSurfaceUse;
@end
@implementation NBBuffer
+ (id)new{return class_createInstance(self,0);}
@synthesize handle=_handle,options=_options,importedSurface=_importedSurface,recyclableSurface=_recyclableSurface,ownsSurfaceUse=_ownsSurfaceUse;
@end
static void holdImport(uint64_t,uint64_t,uint64_t,NBBuffer *,std::vector<NBBuffer *> &){++held;}
__attribute__((objc_root_class))
@interface NSValue {Class isa;@public std::array<uint64_t,3> key;}
+ (id)valueWithBytes:(const void *)bytes objCType:(const char *)type;
@end
@implementation NSValue
+ (id)valueWithBytes:(const void *)bytes objCType:(const char *)type {
    NSValue *value=(NSValue *)class_createInstance(self,0);memcpy(value->key.data(),bytes,24);return value;
}
@end
struct Enumeration {NSUInteger state;id *itemsPtr;NSUInteger *mutationsPtr;NSUInteger extra[5];};
__attribute__((objc_root_class))
@interface NSArray {Class isa;}
- (NSUInteger)countByEnumeratingWithState:(Enumeration *)s objects:(id *)objects count:(NSUInteger)n;
- (NSArray *)allObjects;
@end
@implementation NSArray
- (NSUInteger)countByEnumeratingWithState:(Enumeration *)s objects:(id *)objects count:(NSUInteger)n{return 0;}
- (NSArray *)allObjects{return self;}
@end
__attribute__((objc_root_class))
@interface NSMapTable {Class isa;@public std::map<std::array<uint64_t,3>,NBBuffer *> values;}
+ (id)strongToWeakObjectsMapTable;
- (NBBuffer *)objectForKey:(NSValue *)key;
- (void)setObject:(NBBuffer *)value forKey:(NSValue *)key;
- (void)removeObjectForKey:(NSValue *)key;
- (NSUInteger)count;
- (NSArray *)keyEnumerator;
@end
@implementation NSMapTable
+ (id)strongToWeakObjectsMapTable {NSMapTable *table=(NSMapTable *)class_createInstance(self,0);new (&table->values) std::map<std::array<uint64_t,3>,NBBuffer *>;return table;}
- (NBBuffer *)objectForKey:(NSValue *)key {auto it=values.find(key->key);return it==values.end()?(NBBuffer *)nil:it->second;}
- (void)setObject:(NBBuffer *)value forKey:(NSValue *)key {values[key->key]=value;}
- (void)removeObjectForKey:(NSValue *)key {values.erase(key->key);}
- (NSUInteger)count{return values.size();}
- (NSArray *)keyEnumerator{return (NSArray *)nil;}
@end
static NSMapTable *gSurfaceImports;
FUNCTIONS
int main(){
    unsigned failures=0;
    for(bool render : {false,true})for(uint32_t format : {0x34323076u,0x34323066u,0x78343230u,0x78663230u,0x42475241u}) {
        gCountsSurfaceUse=render;gSurfaceImports=(NSMapTable *)nil;held=0;
        Surface surface{1,format};char pages[4096];
        NBBuffer *buffer=surfaceBuffer(&surface,pages,sizeof pages);
        bool video=format!=0x42475241u;
        if(!buffer || surface.uses || (video && held)){
            std::printf("FAIL cached surface held in use: render=%d format=%x uses=%u held=%u\n",render,format,surface.uses,held);++failures;
        }
        if(surfaceBuffer(&surface,pages,sizeof pages)!=buffer)return 2;
        if(surface.uses || (video && held))++failures;
        // Mapping ownership stays retained while idle; its destruction releases exactly that reference.
        if(surface.refs!=2)return 3;
        NmbBuffer *raw=buffer.handle;raw->release(raw->context,raw->base,raw->bytes);delete raw;
        if(surface.refs!=1 || surface.uses)return 4;
    }
    if(failures)return 1;
    std::puts("PASS: actual import and cache-hit paths leave all NV12/P010 video surfaces recyclable in clients and render server; mapping release balances retention");
}
'''
with tempfile.TemporaryDirectory(prefix='video-surface-cache-') as directory:
    path = Path(directory)
    (path / 'surface.mm').write_text(peer.replace('FUNCTIONS', '\n'.join(functions)))
    subprocess.run(['clang++', '-std=c++17', '-fobjc-runtime=gcc', '-pthread', '-Wall', '-Wextra',
                    '-Werror', '-Wno-unused-function', '-Wno-unused-parameter', str(path / 'surface.mm'),
                    '-lobjc', '-o', str(path / 'surface')], check=True)
    raise SystemExit(subprocess.run([str(path / 'surface')], timeout=5).returncode)
