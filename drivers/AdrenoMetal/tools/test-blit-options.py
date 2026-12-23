#!/usr/bin/env python3
"""Execute the actual options overloads with recording peers on Linux/libobjc."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source', type=Path, default=Path(__file__).resolve().parents[1] / 'NativeBridgeMetalFrontend.mm')
args = parser.parse_args()
source = args.source.read_text()
methods = []
for match in re.finditer(r'^- \(void\)copyFrom(?:Buffer|Texture):', source, re.M):
    end = source.find('\n}', match.start())
    method = source[match.start():end + 2]
    if 'options:(MTLBlitOption)options {' in method:
        # Error strings are opaque to the recording peer; keep the actual branch
        # and selector calls without requiring Apple's constant-string runtime.
        # Only remove optional logging and the separate PVRTC decoder. The regular
        # texture validation, ownership and actual runtime copy calls stay intact.
        for marker in [' if(gLogTextures && textureLogTurn()) {', ' if([(NBTexture *)d pvrtc]) {']:
            start = method.find(marker)
            if start >= 0:
                opening = method.index('{', start)
                depth, at = 1, opening + 1
                while depth:
                    if method[at] == '{': depth += 1
                    elif method[at] == '}': depth -= 1
                    at += 1
                method = method[:start] + method[at:]
        methods.append(method)
if len(methods) != 2:
    print('FAIL: both buffer/texture options selectors must be implemented')
    sys.exit(1)

peer = r'''
#include <cstdio>
#include <cstdint>
#include <array>
#include <initializer_list>
using NSUInteger=unsigned long;
using BOOL=bool;
struct MTLSize {NSUInteger width,height,depth;};
struct MTLOrigin {NSUInteger x,y,z;};
using MTLBlitOption=NSUInteger;
constexpr MTLBlitOption MTLBlitOptionNone=0;
@protocol MTLBuffer @end
@protocol MTLTexture @end
extern "C" id class_createInstance(Class,unsigned long);
struct NmbBuffer{};struct NmbTexture{};struct NmbEncoder{};
__attribute__((objc_root_class))
@interface NBBuffer <MTLBuffer> {Class isa;}
+ (id)new;
- (NmbBuffer *)handle;
@end
@implementation NBBuffer
+ (id)new{return class_createInstance(self,0);}
- (NmbBuffer *)handle{return reinterpret_cast<NmbBuffer *>(self);}
@end
__attribute__((objc_root_class))
@interface NBTexture <MTLTexture> {Class isa;}
+ (id)new;
- (NmbTexture *)handle;
@end
@implementation NBTexture
+ (id)new{return class_createInstance(self,0);}
- (NmbTexture *)handle{return reinterpret_cast<NmbTexture *>(self);}
@end
__attribute__((objc_root_class))
@interface Command {Class isa;@public bool refused;unsigned writes;}
+ (id)new;
- (void)noteSurfaceWrite:(NBTexture *)texture;
@end
@implementation Command
+ (id)new{return class_createInstance(self,0);}
- (void)noteSurfaceWrite:(NBTexture *)texture{(void)texture;++writes;}
@end
struct Record {unsigned calls;id source,destination;NSUInteger offset,row,image,slice,level;MTLSize size;MTLOrigin origin;};
static Record up{},down{};
static Command *command;
static bool nmb_blit_buffer_to_texture_options(NmbEncoder *,NmbBuffer *s,uint64_t o,uint64_t row,uint64_t image,
 const uint64_t *z,NmbTexture *d,uint64_t slice,uint64_t level,const uint64_t *origin,uint64_t options) {
 if(options)return false;
 up={up.calls+1,(id)s,(id)d,o,row,image,slice,level,{z[0],z[1],z[2]},{origin[0],origin[1],origin[2]}};return true;
}
static bool nmb_blit_texture_to_buffer_options(NmbEncoder *,NmbTexture *s,uint64_t slice,uint64_t level,const uint64_t *origin,
 const uint64_t *z,NmbBuffer *d,uint64_t o,uint64_t row,uint64_t image,uint64_t options) {
 if(options)return false;
 down={down.calls+1,(id)s,(id)d,o,row,image,slice,level,{z[0],z[1],z[2]},{origin[0],origin[1],origin[2]}};return true;
}
#define NB_OBJECTS(...) std::array<id,1>{(id)__VA_ARGS__}.data()
#define ENCODE(...) __VA_ARGS__
__attribute__((objc_root_class))
@interface Blit {Class isa;}
+ (id)new;
- (Command *)commandBuffer;
- (NmbEncoder *)handle;
- (bool)buffers:(id *)objects count:(NSUInteger)count;
- (bool)textures:(id *)objects count:(NSUInteger)count;
- (BOOL)check:(bool)ok what:(const char *)what;
@end
@implementation Blit
+ (id)new{return class_createInstance(self,0);}
- (Command *)commandBuffer{return command;}
- (NmbEncoder *)handle{return nullptr;}
- (bool)buffers:(id *)objects count:(NSUInteger)count{return objects && count==1 && objects[0];}
- (bool)textures:(id *)objects count:(NSUInteger)count{return objects && count==1 && objects[0];}
- (BOOL)check:(bool)ok what:(const char *)what{(void)what;if(!ok)command->refused=true;return ok;}
METHODS
@end
static bool matches(Record r,id source,id destination) {
 return r.calls==1 && r.source==source && r.destination==destination && r.offset==256 && r.row==512 && r.image==8192 &&
 r.slice==3 && r.level==2 && r.size.width==7 && r.size.height==4 && r.size.depth==1 && r.origin.x==3 && r.origin.y==2 && r.origin.z==0;
}
int main() {
 command=[Command new];Blit *blit=[Blit new];id a=[NBBuffer new],b=[NBTexture new];
 for(NSUInteger options : {MTLBlitOptionNone,8ul}) {
  [blit copyFromBuffer:(id<MTLBuffer>)a sourceOffset:256 sourceBytesPerRow:512 sourceBytesPerImage:8192 sourceSize:MTLSize{7,4,1}
   toTexture:(id<MTLTexture>)b destinationSlice:3 destinationLevel:2 destinationOrigin:MTLOrigin{3,2,0} options:options];
  [blit copyFromTexture:(id<MTLTexture>)b sourceSlice:3 sourceLevel:2 sourceOrigin:MTLOrigin{3,2,0} sourceSize:MTLSize{7,4,1}
   toBuffer:(id<MTLBuffer>)a destinationOffset:256 destinationBytesPerRow:512 destinationBytesPerImage:8192 options:options];
  if(command->refused!=(options!=0) || !matches(up,a,b) || !matches(down,b,a))return 1;
 }
 std::puts("PASS: actual regular-format options overloads preserve both copy directions/layouts and propagate runtime refusal");
}
'''
peer = peer.replace('#include <cstdio>', '#include <cstdio>\n#include <initializer_list>')
with tempfile.TemporaryDirectory(prefix='blit-options-') as directory:
    path = Path(directory)
    (path / 'blit.mm').write_text(peer.replace('METHODS', '\n'.join(methods)))
    subprocess.run(['clang++', '-std=c++17', '-fobjc-runtime=gcc', '-Wall', '-Wextra', '-Werror',
                    str(path / 'blit.mm'), '-lobjc', '-o', str(path / 'blit')], check=True)
    sys.exit(subprocess.run([str(path / 'blit')], timeout=5).returncode)
