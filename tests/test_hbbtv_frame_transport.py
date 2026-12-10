#!/usr/bin/env python3
"""Exercise the production batched/shm RPC bodies, real capture and store."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
web = (root / 'web.cpp').read_text()
def function(signature):
    start = web.index(signature)
    opening = web.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (web[end] == '{') - (web[end] == '}')
        end += 1
    return web[start:end]

source = r'''
#include "service/vdrsuite_hbbtv_frame_capture.h"
#include <cassert>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>
std::vector<VdrWebHbbtvPresentationChangedV1> events;
void VdrSuiteHbbtvPublishPresentationChanged(VdrWebHbbtvPresentationChangedV1& e) {
    events.push_back(e);
}
struct Runtime { bool owned = true; bool KeepsBrowserAlive() { return owned; } };
Runtime runtime;
Runtime* vdrSuiteHbbtvRuntimeService = &runtime;
struct Rect { int x, y, width, height; std::string data; };
struct ProcessOsdFrameType { int render_width, render_height; bool qoi; std::vector<Rect> rects; };
struct ProcessOsdShmType { int render_width, render_height; std::string name; std::vector<Rect> rects; };
struct VideoPlayer { static void SetBrowserSize(int, int) {} };
std::recursive_mutex pixmap_mutex;
bool missingPageLogged = false;
void logMissingPage(const char*) {}
std::runtime_error createException(int, const char* msg) { return std::runtime_error(msg); }
struct WebOSDPage {
    static WebOSDPage* current;
    int nativeFrames = 0, nativeShm = 0;
    static WebOSDPage* Get() { return current; }
    bool drawFrame(const ProcessOsdFrameType&) { ++nativeFrames; return true; }
    bool drawShmFrame(const ProcessOsdShmType&) { ++nativeShm; return true; }
};
WebOSDPage* WebOSDPage::current = nullptr;
struct VdrPluginWebServer {
    bool ProcessOsdFrame(const ProcessOsdFrameType&);
    bool ProcessOsdShm(const ProcessOsdShmType&);
};
'''
source += function('bool VdrPluginWebServer::ProcessOsdFrame(') + '\n'
source += function('bool VdrPluginWebServer::ProcessOsdShm(') + '\n'
source += r'''
VdrWebHbbtvPresentationV2 readMeta(uint64_t known = 0) {
    VdrWebHbbtvPresentationV2 meta{};
    meta.structSize = sizeof(meta);
    meta.operation = VDRWEB_HBBTV_PRESENTATION_META;
    meta.frameRevision = known;
    std::strcpy(meta.sessionId, "frame-transport");
    assert(VdrSuiteHbbtvPresentationStore::Read(meta));
    return meta;
}
std::vector<uint8_t> pixels(const VdrWebHbbtvPresentationV2& meta) {
    auto chunk = meta;
    chunk.operation = VDRWEB_HBBTV_PRESENTATION_CHUNK;
    chunk.offset = 0;
    assert(VdrSuiteHbbtvPresentationStore::Read(chunk));
    assert(chunk.result == VDRWEB_HBBTV_PRESENTATION_RESULT_OK);
    assert(chunk.returnedBytes == meta.encodedBytes);
    qoi_desc desc{};
    void* p = qoi_decode(chunk.data, static_cast<int>(chunk.returnedBytes), &desc, 4);
    assert(p);
    auto* bytes = static_cast<uint8_t*>(p);
    std::vector<uint8_t> out(bytes, bytes + desc.width * desc.height * 4);
    free(p);
    return out;
}
int main() {
    VdrPluginWebServer server;
    VdrSuiteHbbtvPresentationStore::BeginSession("frame-transport");
    std::string red("\x00\x00\xff\xff",4), green("\x00\xff\x00\xff",4);
    ProcessOsdFrameType raw{2,2,false,{{0,0,1,1,red},{1,1,1,1,green}}};
    // No local OSD, as during a remote Suite-owned session.
    assert(server.ProcessOsdFrame(raw));
    auto full = readMeta();
    assert(full.result == VDRWEB_HBBTV_PRESENTATION_RESULT_OK);
    assert(full.frameRevision == 1 && events.size() == 1);
    assert(full.visibility == VDRWEB_HBBTV_PRESENTATION_VISIBILITY_VISIBLE);
    auto rgba = pixels(full);
    assert(rgba[0] == 255 && rgba[3] == 255 && rgba[13] == 255);
    auto invalid = raw;
    invalid.rects[1].data.clear();
    assert(!server.ProcessOsdFrame(invalid));
    assert(events.size() == 1 && readMeta().frameRevision == 1);

    qoi_desc desc{}; desc.width = desc.height = 1; desc.channels = 4;
    int size = 0;
    void* encoded = qoi_encode(red.data(), &desc, &size);
    assert(encoded);
    ProcessOsdFrameType qoi{2,2,true,{{1,0,1,1,std::string(static_cast<char*>(encoded),size)}}};
    free(encoded);
    assert(server.ProcessOsdFrame(qoi));
    auto patch = readMeta(1);
    assert(patch.frameRevision == 2 && patch.baseRevision == 1 && events.size() == 2);
    assert(patch.patchX == 1 && patch.patchY == 0 && patch.patchWidth == 1);
    assert(pixels(patch)[0] == 255);
    qoi.rects[0].width = 2;
    assert(!server.ProcessOsdFrame(qoi));
    assert(events.size() == 2);

    char name[] = "/dev/shm/vdrsuite-frame-test-XXXXXX";
    int fd = mkstemp(name);
    assert(fd >= 0);
    std::string bytes(16, '\0');
    bytes.replace(8,4,green);
    assert(write(fd, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()));
    ProcessOsdShmType shm{2,2,std::string(name).substr(9),{{0,1,2,1,{}}}};
    assert(server.ProcessOsdShm(shm));
    patch = readMeta(2);
    assert(patch.frameRevision == 3 && patch.baseRevision == 2 && events.size() == 3);
    assert(patch.patchY == 1 && patch.patchWidth == 2);
    rgba = pixels(patch);
    assert(rgba[1] == 255 && rgba[3] == 255 && rgba[7] == 0);
    assert(ftruncate(fd, 1) == 0);
    assert(!server.ProcessOsdShm(shm));
    close(fd);
    unlink(name);
    assert(!server.ProcessOsdShm(shm));
    assert(events.size() == 3);
    // Native television continues to use exactly the existing drawing methods.
    runtime.owned = false;
    WebOSDPage native;
    WebOSDPage::current = &native;
    assert(server.ProcessOsdFrame(raw) && native.nativeFrames == 1);
    assert(server.ProcessOsdShm(shm) && native.nativeShm == 1);
    assert(events.size() == 3);
}
'''
with tempfile.TemporaryDirectory(prefix='hbbtv-frame-') as directory:
    cpp = Path(directory) / 'transport.cpp'
    binary = Path(directory) / 'transport'
    cpp.write_text(source)
    subprocess.run([os.environ.get('CXX', 'g++'), '-std=c++17', '-Wall',
        '-Wextra', '-pedantic', '-pthread', '-I', str(root), str(cpp),
        str(root / 'service/vdrsuite_hbbtv_presentation_service.cpp'),
        str(root / 'qoi_impl.cpp'), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('RESULT=HBBTV_FRAME_TRANSPORT_PASS')
