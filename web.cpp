/*
 * web.c: A plugin for the Video Disk Recorder
 *
 * See the README file for copyright information and how to reach the author.
 *
 * $Id$
 */

#include <getopt.h>
#include <unistd.h>
#include <vdr/plugin.h>
#include <vdr/remote.h>
#include <vdr/tools.h>
#include <vdr/videodir.h>
#include <Magick++.h>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <atomic>

#include <memory>
#include <utility>
#include "web.h"
#include "BrowserClient.h"
#include "TransportBuffer.h"
#include "ini.h"
#include "webosdpage.h"
#include "status.h"
#include "service/vdrsuite_hbbtv_receiver.h"
#include <map>
#include "videocontrol.h"
#include "service/vdrsuite_hbbtv_discovery_service.h"
#include "service/vdrsuite_hbbtv_runtime_service.h"
#include "service/vdrsuite_hbbtv_presentation_service.h"
#include "service/vdrsuite_hbbtv_frame_capture.h"
#include "service/vdrsuite_hbbtv_media_service.h"
#include "dummyosd.h"
#include "debuglog.h"
#include "hbbtvhint.h"
#include "setup.h"
#include "streamevent.h"
#include "downloadmenu.h"

void VdrSuiteHbbtvPublishPresentationChanged(VdrWebHbbtvPresentationChangedV1& event) {
    (void)cPluginManager::CallFirstService(
        VDRWEB_SERVICE_HBBTV_PRESENTATION_CHANGED_V1, &event);
}

#define TSDIR  "%s/web/%s/%4d-%02d-%02d.%02d.%02d.%d-%d.rec"

TThreadedServer *thriftServer;

static const char *MAINMENUENTRY = "Web";
static char *MAINMENUENTRYALT = nullptr;

bool saveTS;
char* currentTSFilename;
char *currentTSDir;

std::string browserIp;
int browserPort;

std::string transcoderIp;
int transcoderPort;

std::string vdrIp;
int vdrPort;

bool bindAll;

cHbbtvDeviceStatus *hbbtvDeviceStatus;

VideoPlayer* videoPlayer = nullptr;

std::string videoInfo;

BrowserClient* browserClient;

namespace
{

constexpr const char *VDRSUITE_HBBTV_BLANK_PAGE =
    "http://localhost/internal/blank/page";

enum class VdrSuiteHbbtvUiCommandType {
    None,
    Launch,
    FinalizeClose,
    ResetPlayer};

struct VdrSuiteHbbtvUiCommand {
    VdrSuiteHbbtvUiCommandType type = VdrSuiteHbbtvUiCommandType::None;
    std::string sessionId;
    std::string channelId;
    std::string videoInfo;
    bool mse = false;
};

std::mutex vdrSuiteHbbtvUiMutex;
VdrSuiteHbbtvUiCommand vdrSuiteHbbtvUiCommand;
std::unique_ptr<VdrSuiteHbbtvRuntimeService> vdrSuiteHbbtvRuntimeService;
// Fence late remote callbacks until a native launch acquires the browser.
std::atomic<bool> suiteBrowserDetached{false};

bool suiteOwnsBrowser()
{
    return vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive();
}

bool nativeOutputBlocked()
{
    return suiteBrowserDetached.load() || suiteOwnsBrowser();
}

bool queueVdrSuiteHbbtvUiCommand(
    VdrSuiteHbbtvUiCommandType type,
    const std::string& sessionId,
    const std::string& channelId = {},
    const std::string& queuedVideoInfo = {},
    bool queuedMse = false)
{
    {
        std::lock_guard<std::mutex> lock(vdrSuiteHbbtvUiMutex);
        if (vdrSuiteHbbtvUiCommand.type != VdrSuiteHbbtvUiCommandType::None)
            return false;

        vdrSuiteHbbtvUiCommand.type = type;
        vdrSuiteHbbtvUiCommand.sessionId = sessionId;
        vdrSuiteHbbtvUiCommand.channelId = channelId;
        vdrSuiteHbbtvUiCommand.videoInfo = queuedVideoInfo;
        vdrSuiteHbbtvUiCommand.mse = queuedMse;
    }

    // Remote lifecycle runs on the main thread without opening a native menu.
    if (type == VdrSuiteHbbtvUiCommandType::ResetPlayer)
        cRemote::CallPlugin("web");
    return true;
}

VdrSuiteHbbtvUiCommand takeVdrSuiteHbbtvUiCommand(bool remote)
{
    std::lock_guard<std::mutex> lock(vdrSuiteHbbtvUiMutex);
    const auto type = vdrSuiteHbbtvUiCommand.type;
    const bool remoteCommand = type == VdrSuiteHbbtvUiCommandType::Launch ||
        type == VdrSuiteHbbtvUiCommandType::FinalizeClose;
    if (type == VdrSuiteHbbtvUiCommandType::None || remote != remoteCommand)
        return {};
    VdrSuiteHbbtvUiCommand command = std::move(vdrSuiteHbbtvUiCommand);
    vdrSuiteHbbtvUiCommand = {};
    return command;
}

void clearVdrSuiteHbbtvUiCommand()
{
    std::lock_guard<std::mutex> lock(vdrSuiteHbbtvUiMutex);
    vdrSuiteHbbtvUiCommand = {};
}

std::uint64_t monotonicMilliseconds()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

}

namespace {
struct BackgroundAit {
    cDevice *device;
    std::string id;
    std::unique_ptr<cAitFilter> filter;

    ~BackgroundAit() {
        if (filter) {
            device->Detach(filter.get());
            VdrSuiteHbbtvDiscoveryStore::Background(id, false);
        }
    }
};

std::mutex aitMutex;
bool acceptingAit = false;
std::map<const void *, BackgroundAit> backgroundAit;

bool BindBackgroundAit(const VdrWebHbbtvReceiverV1 &request) {
    if (request.size != sizeof(request) || !request.lease) return false;
    std::lock_guard<std::mutex> lock(aitMutex);
    if (!acceptingAit) return false;
    if (request.deviceIndex == -1) {
        backgroundAit.erase(request.lease);
        return true;
    }
    auto *device = cDevice::GetDevice(request.deviceIndex);
    if (!device || !std::memchr(request.channelId, 0, sizeof(request.channelId)) ||
        backgroundAit.count(request.lease)) return false;
    std::unique_ptr<cAitFilter> filter;
    {
        LOCK_CHANNELS_READ
        auto *channel = Channels->GetByChannelID(tChannelID::FromString(request.channelId));
        if (!channel || channel->GroupSep() || !device->IsTunedToTransponder(channel) ||
            std::string(*channel->GetChannelID().ToString()) != request.channelId) return false;
        filter.reset(new cAitFilter(*channel, true));
    }
    // Never hold the VDR channel lock across a section-handler operation.
    auto &binding = backgroundAit[request.lease];
    binding.device = device;
    binding.id = request.channelId;
    binding.filter = std::move(filter);
    VdrSuiteHbbtvDiscoveryStore::Background(binding.id, true);
    device->AttachFilter(binding.filter.get());
    return true;
}
}

enum OSD_COMMAND {
    // normal commands
    OPEN,
    REOPEN,
    CLOSE,

    // start specific applications
    MAIN,
    M3U,
    URL,

    // the download menu, during a video the selection and the page afterwards
    DOWNLOADS,
    DOWNLOAD_SELECT,
    SHOW_PLAYER_PAGE
};

OSD_COMMAND nextOsdCommand = OPEN;
bool useOutputDeviceScale = false;
bool useDummyOsd = false;
bool measureOsd = false;

int nr = 0;

int lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight;

// parameters for calling application
std::string param_url;
std::string param_m3uContent;
std::string param_userAgent;
std::string param_referrer;
std::string param_cookie;

void createTSFileName() {
    if (currentTSFilename != nullptr) {
        delete currentTSFilename;
        currentTSFilename = nullptr;
    }

    if (currentTSDir != nullptr) {
        delete currentTSDir;
        currentTSDir = nullptr;
    }

    time_t now = time(nullptr);
    struct tm tm_r;
    struct tm *t = localtime_r(&now, &tm_r);

    currentTSDir = strdup(cString::sprintf(TSDIR, cVideoDirectory::Name(), *cString::sprintf("%lu", now), t->tm_year + 1900, t->tm_mon + 1, t->tm_mday, t->tm_hour, t->tm_min, 0, 0));
    currentTSFilename = strdup(cString::sprintf("%s/00001.ts", currentTSDir));
}

extern WebOSDPage *playerWebOsdPage;

// videoPlayer is used by the thrift worker threads and cRegularWorker
std::recursive_mutex playerMutex;

// Returns true if c is the currently launched cControl
static bool isCurrentControl(cControl *c) {
#if VDRVERSNUM >= 20803
    // cControl::Control() gives up after 100ms outside the main thread
    for (int i = 0; i < 20; ++i) {
        cMutexLock controlLock;
        bool lockedOtherwise = false;
        cControl *current = cControl::Control(controlLock, true, &lockedOtherwise);
        if (!lockedOtherwise) {
            return current == c;
        }
    }
    return false;
#else
    cMutexLock controlLock;
    return cControl::Control(controlLock, true) == c;
#endif
}

// Removes the player page and the video player together. The page must not
// keep a dangling cControl::player, and an existing page must not be passed to
// cControl::Launch() again, because Launch() deletes the current control first.
static void releasePlayer() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    WebOSDPage *page = playerWebOsdPage;
    if (page != nullptr) {
        page->SetPlayer(nullptr);

        if (isCurrentControl(page)) {
            cControl::Shutdown();
        } else {
            delete page;
        }
    }

    if (videoPlayer != nullptr) {
        VideoPlayer *copy = videoPlayer;
        videoPlayer = nullptr;
        delete copy;
    }
}

void stopVideo() {
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        // The application stays open. Until VDR shows its page again there is
        // neither a page nor a player: IsWebActive() must not report the end of
        // the application to the browser meanwhile, it would close it.
        nextOsdCommand = REOPEN;

        releasePlayer();

        // The player switches to full screen when it goes, but the application
        // stays open: show TV again where the application last placed the video.
        // It may have done so already while the video was still playing.
        if (lastVideoWidth > 0 && lastVideoHeight > 0) {
            VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
        }

        cRemote::CallPlugin("web");
    }
}

// The browser sends some frames after the page has been closed: log it only once
// until a page is open again.
static std::atomic<bool> missingPageLogged(false);

static void logMissingPage(const char *request) {
    if (!missingPageLogged.exchange(true)) {
        dsyslog("[vdrweb] %s: OSD update while no page is open", request);
    }
}

inline OperationFailed createException(int code, std::string reason) {
    OperationFailed io;
    io.code = code;
    io.reason = reason;

    return io;
}

VdrPluginWebServer::~VdrPluginWebServer() {
}

void VdrPluginWebServer::ping() {
}

bool VdrPluginWebServer::ProcessOsdUpdate(const ProcessOsdUpdateType &input) {
    DEBUGLOG("[vdrweb] VdrPluginWebServer::ProcessOsdUpdate");

    if (vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive()) {
        const std::uint64_t expected =
            std::uint64_t(input.width > 0 ? input.width : 0) *
            std::uint64_t(input.height > 0 ? input.height : 0) * 4U;
        if (expected != input.data.size())
            throw createException(400, "invalid HbbTV pixel buffer size");
        return VdrSuiteHbbtvPresentationStore::ApplyBgraPatch(
            reinterpret_cast<const std::uint8_t *>(input.data.data()),
            input.disp_width, input.disp_height, input.x, input.y,
            input.width, input.height);
    }

    VideoPlayer::SetBrowserSize(input.disp_width, input.disp_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // illegal request -> abort
        logMissingPage("ProcessOsdUpdate");
        throw createException(400, "webOsdPage is null");
    }
    missingPageLogged = false;

    if (!page->drawImage((uint8_t*)input.data.c_str(), input.disp_width, input.disp_height, input.x, input.y, input.width, input.height)) {
        throw createException(400, "ProcessOsdUpdate failed");
    }

    return true;
}

bool VdrPluginWebServer::ProcessOsdUpdateQOI(const ProcessOsdUpdateQOIType &input) {
    DEBUGLOG("[vdrweb] VdrPluginWebServer::ProcessOsdUpdateQOI");

    if (vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive()) {
        return VdrSuiteHbbtvPresentationStore::ApplyQoiPatch(
            input.image_data, input.render_width, input.render_height,
            input.x, input.y);
    }

    VideoPlayer::SetBrowserSize(input.render_width, input.render_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // illegal request -> abort
        logMissingPage("ProcessOsdUpdate");
        throw createException(400, "webOsdPage is null");
    }
    missingPageLogged = false;

    if (!page->drawImageQOI(input.image_data, input.render_width, input.render_height, input.x, input.y)) {
        throw createException(400, "ProcessOsdUpdate failed");
    }

    return true;
}

bool VdrPluginWebServer::ProcessTSPacket(const ProcessTSPacketType &input) {
    // DEBUGLOG("VdrPluginWebServer::ProcessTSPacket");

    VdrSuiteHbbtvMediaStore::AppendTs(
        reinterpret_cast<const std::uint8_t *>(input.ts.data()),
        input.ts.size());

    if (saveTS) {
        FILE* f = fopen(currentTSFilename, "a");
        if (f != nullptr) {
            fwrite((uint8_t *)input.ts.c_str(), input.ts.length(), 1, f);
            fclose(f);
        }
    }

    if (nativeOutputBlocked())
        return true;

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->PlayPacket((uint8_t *) input.ts.c_str(), (int) input.ts.length());

        /*
        if (videoPlayer && videoPlayer->hasTsError()) {
            // stop video streaming
            stopVideo();
            browserClient->StopVideo("VideoPlayer is null or ts stream has errors");
        }
        */
    } else {
        // No video Player? Stop streaming
        stopVideo();
    }

    return true;
}

bool VdrPluginWebServer::StartVideo(const StartVideoType &input) {
    dsyslog("[vdrweb] StartVideo received");
    if (suiteBrowserDetached && !suiteOwnsBrowser())
        return false;

    if (vdrSuiteHbbtvRuntimeService)
        vdrSuiteHbbtvRuntimeService->RetainMediaChannel();
    if (!VdrSuiteHbbtvMediaStore::BeginVideo(input.videoInfo)) {
        dsyslog("[vdrweb] VDR-Suite HbbTV media source unavailable");
    }

    // The Suite consumes TS and browser pixels directly. Launching a local
    // cControl here tears down the OSD and makes CEF's watchdog blank the page.
    if (vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive()) {
        if (saveTS) {
            createTSFileName();
            if (!MakeDirs(currentTSDir, true))
                return false;
        }
        return true;
    }

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    // a following ResetVideo with the same format only clears the device
    videoInfo = input.videoInfo;

    WebOSDPage* page;
    nextOsdCommand = CLOSE;
    cRemote::CallPlugin("web");

    // remove a player page left over from the previous video
    releasePlayer();

    page = WebOSDPage::Create(useOutputDeviceScale, PLAYER);
    page->Display();

    videoPlayer = new VideoPlayer();
    videoPlayer->SetMse(input.mse);
    page->SetPlayer(videoPlayer);

    cControl::Launch(page);
    cControl::Attach();

    if (saveTS) {
        // create directory if necessary
        createTSFileName();
        if (!MakeDirs(currentTSDir, true)) {
            esyslog("[vdrweb]: can't create directory %s", currentTSDir);
        }
    }

    return true;
}

bool VdrPluginWebServer::StopVideo() {
    dsyslog("[vdrweb] StopVideo received");

    VdrSuiteHbbtvMediaStore::StopVideo();
    if (!nativeOutputBlocked())
        stopVideo();
    return true;
}

bool VdrPluginWebServer::PauseVideo() {
    dsyslog("[vdrweb] PauseVideo received");

    VdrSuiteHbbtvMediaStore::PauseVideo();
    if (nativeOutputBlocked())
        return true;
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->Pause();
    }

    return true;
}

bool VdrPluginWebServer::ResumeVideo() {
    dsyslog("[vdrweb] ResumeVideo received");

    VdrSuiteHbbtvMediaStore::ResumeVideo();
    if (nativeOutputBlocked())
        return true;
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->Resume();
    }

    return true;
}

bool VdrPluginWebServer::Seeked() {
    if (nativeOutputBlocked())
        return true;
    dsyslog("[vdrweb] Seeked received");

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->ResetVideo();
    }

    return true;
}

// Like on a TV: without the application the video is fullscreen again, and the
// window of the application doesn't apply to the next one.
// The window is kept for the application shown again (REOPEN, e.g. after the downloads).
static cRect closedVideoWindow;
// set from the close of the application until the next one is opened
static std::atomic<bool> videoWindowClosed(false);

void CloseVideoWindow() {
    // the page is closed for a video of the application (CLOSE), not left
    if (nextOsdCommand == CLOSE || playerWebOsdPage != nullptr) {
        return;
    }

    dsyslog("[vdrweb] the application is closed, the video is fullscreen again");
    closedVideoWindow.Set(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    videoWindowClosed = true;
    lastVideoX = lastVideoY = lastVideoWidth = lastVideoHeight = 0;
    VideoPlayer::setVideoFullscreen();
}

bool VdrPluginWebServer::VideoSize(const VideoSizeType &input) {
    dsyslog("[vdrweb] Incoming request /VideoSize with x %d, y %d, width %d, height %d", input.x, input.y, input.w, input.h);

    if (suiteOwnsBrowser()) {
        VdrSuiteHbbtvMediaStore::SetVideoSize(input.x, input.y, input.w, input.h);
        return true;
    }

    // Late remote geometry must never fall through to the physical device.
    if (nativeOutputBlocked() || videoWindowClosed) {
        dsyslog("[vdrweb] VideoSize ignored, the application is closed");
        return true;
    }

    lastVideoX = input.x;
    lastVideoY = input.y;
    lastVideoWidth = input.w;
    lastVideoHeight = input.h;

    VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);

    return true;
}

bool VdrPluginWebServer::VideoFullscreen() {
    dsyslog("[vdrweb] VideoFullscreen received");

    if (suiteOwnsBrowser()) {
        VdrSuiteHbbtvMediaStore::SetVideoFullscreen();
        return true;
    }
    if (nativeOutputBlocked())
        return true;

    lastVideoX = lastVideoY = lastVideoWidth = lastVideoHeight = 0;
    VideoPlayer::setVideoFullscreen();

    return true;
}

bool VdrPluginWebServer::ResetVideo(const ResetVideoType &input) {
    dsyslog(
        "[vdrweb] ResetVideo received: Coords x=%d, y=%d, w=%d, h=%d",
        lastVideoX,
        lastVideoY,
        lastVideoWidth,
        lastVideoHeight);

    if (vdrSuiteHbbtvRuntimeService)
        vdrSuiteHbbtvRuntimeService->RetainMediaChannel();
    if (!VdrSuiteHbbtvMediaStore::ResetVideo(input.videoInfo)) {
        dsyslog("[vdrweb] VDR-Suite HbbTV media reset unavailable");
    }

    if (saveTS) {
        createTSFileName();
        if (!MakeDirs(currentTSDir, true)) {
            esyslog(
                "[vdrweb]: can't create directory %s",
                currentTSDir);
        }
    }

    if (nativeOutputBlocked())
        return true;

    if (!queueVdrSuiteHbbtvUiCommand(
            VdrSuiteHbbtvUiCommandType::ResetPlayer,
            {},
            {},
            input.videoInfo,
            input.mse))
    {
        dsyslog(
            "[vdrweb] VDR-Suite HbbTV player reset queue busy; "
            "native player reset skipped");
    }

    return true;
}

bool VdrPluginWebServer::SelectAudioTrack(const SelectAudioTrackType &input) {
    dsyslog("[vdrweb] SelectAudioTrack received");
    // Remote track requests must not select tracks on the physical TV.
    if (nativeOutputBlocked())
        return false;

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    // also for live TV (video/broadcast), the tracks belong to the device
    return VideoPlayer::SelectTrack(false, atoi(input.audioTrack.c_str()));
}

bool VdrPluginWebServer::IsWebActive() {
    if (vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive())
        return true;
    std::lock_guard<std::recursive_mutex> lock(playerMutex);
    // REOPEN keeps the application alive between player and OSD.
    return (WebOSDPage::Get() != nullptr) || (videoPlayer != nullptr) || nextOsdCommand == REOPEN;
}

bool VdrPluginWebServer::SelectSubtitleTrack(const SelectSubtitleTrackType &input) {
    dsyslog("[vdrweb] SelectSubtitleTrack received");
    // Remote track requests must not select tracks on the physical TV.
    if (nativeOutputBlocked())
        return false;

    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    return VideoPlayer::SelectTrack(true, atoi(input.subtitleTrack.c_str()));
}

bool VdrPluginWebServer::EndOfStream() {
    if (nativeOutputBlocked())
        return true;
    std::lock_guard<std::recursive_mutex> lock(playerMutex);

    if (videoPlayer != nullptr) {
        videoPlayer->SetEndOfStream();
    }

    return true;
}

bool VdrPluginWebServer::OsdEmpty(const OsdEmptyType &input) {
    if (nativeOutputBlocked())
        return true;
    WebOSDPage::SetEmpty(input.empty);
    return true;
}

bool VdrPluginWebServer::ProcessOsdShm(const ProcessOsdShmType &input) {
    // A Suite-owned browser session can outlive the native VDR OSD.
    // Publish the complete dirty-region batch without depending on a page.
    if (vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive()) {
        return VdrSuiteHbbtvFrameCapture::CaptureShmFrame(input);
    }

    VideoPlayer::SetBrowserSize(input.render_width, input.render_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // the frame is dropped, false would switch the browser to thrift
        logMissingPage("ProcessOsdShm");
        return true;
    }
    missingPageLogged = false;

    return page->drawShmFrame(input);
}

// setChannel() of an application: VDR switches the channel in the main thread
static std::mutex switchMutex;
static std::condition_variable switchCondition;
static int switchNumber = 0;        // the requested channel, 0: none
static bool switchDone = false;
static bool switchResult = false;

bool VdrPluginWebServer::SwitchChannel(const SwitchChannelType &input) {
    if (nativeOutputBlocked())
        return false;
    int number = 0;
    {
        LOCK_CHANNELS_READ
        const cChannel *channel = nullptr;

        if (!input.channelId.empty()) {
            channel = Channels->GetByChannelID(tChannelID::FromString(input.channelId.c_str()));
        }

        // the same service may be received from several sources: the one of the current channel
        if (channel == nullptr && input.sid > 0) {
            const cChannel *current = Channels->GetByNumber(cDevice::CurrentChannel());
            for (const cChannel *c = Channels->First(); c != nullptr; c = Channels->Next(c)) {
                if (c->GroupSep() || c->Nid() != input.onid || c->Tid() != input.tsid || c->Sid() != input.sid) {
                    continue;
                }
                if (channel == nullptr || (current != nullptr && c->Source() == current->Source() && channel->Source() != current->Source())) {
                    channel = c;
                }
            }
        }

        if (channel != nullptr) {
            number = channel->Number();
        }
    }

    if (number == 0) {
        isyslog("[vdrweb] SwitchChannel: unknown channel %s %d.%d.%d", input.channelId.c_str(), input.onid, input.tsid, input.sid);
        return false;
    }

    std::unique_lock<std::mutex> lock(switchMutex);
    switchNumber = number;
    switchDone = false;

    if (!switchCondition.wait_for(lock, std::chrono::seconds(5), [] { return switchDone; })) {
        switchNumber = 0;
        esyslog("[vdrweb] SwitchChannel: channel %d not switched in time", number);
        return false;
    }

    return switchResult;
}

static void SwitchChannelInMainThread() {
    int number;
    {
        std::lock_guard<std::mutex> lock(switchMutex);
        number = switchNumber;
        switchNumber = 0;
    }

    if (number == 0) {
        return;
    }

    bool result;
    {
        LOCK_CHANNELS_READ
        result = Channels->SwitchTo(number);
    }

    {
        std::lock_guard<std::mutex> lock(switchMutex);
        switchResult = result;
        switchDone = true;
    }
    switchCondition.notify_all();
}

bool VdrPluginWebServer::StreamEventFilter(const StreamEventFilterType &input) {
    dsyslog("[vdrweb] StreamEventFilter: component tag %d, %s", input.componentTag, input.enable ? "on" : "off");
    return StreamEventsRequest(input.componentTag, input.enable);
}

bool VdrPluginWebServer::ProcessOsdFrame(const ProcessOsdFrameType &input) {
    // A Suite-owned browser session can outlive the native VDR OSD.
    // Publish the complete dirty-region batch without depending on a page.
    if (vdrSuiteHbbtvRuntimeService != nullptr &&
        vdrSuiteHbbtvRuntimeService->KeepsBrowserAlive()) {
        return VdrSuiteHbbtvFrameCapture::CaptureFrame(input);
    }

    VideoPlayer::SetBrowserSize(input.render_width, input.render_height);

    // the page must not be deleted while drawing
    std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);

    WebOSDPage* page = WebOSDPage::Get();
    if (page == nullptr) {
        // illegal request -> abort
        logMissingPage("ProcessOsdFrame");
        throw createException(400, "webOsdPage is null");
    }
    missingPageLogged = false;

    if (!page->drawFrame(input)) {
        throw createException(400, "ProcessOsdFrame failed");
    }

    return true;
}

VdrPluginWebIf *VdrPluginWebCloneFactory::getHandler(const TConnectionInfo &connInfo) {
    std::shared_ptr<TSocket> sock = std::dynamic_pointer_cast<TSocket>(connInfo.transport);

    /*
    std::cout << "Incoming connection" << "\n";
    std::cout << "\tSocketInfo: "  << sock->getSocketInfo() << "\n";
    std::cout << "\tPeerHost: "    << sock->getPeerHost() << "\n";
    std::cout << "\tPeerAddress: " << sock->getPeerAddress() << "\n";
    std::cout << "\tPeerPort: "    << sock->getPeerPort() << "\n";
    */

    return new VdrPluginWebServer();
}

void VdrPluginWebCloneFactory::releaseHandler(CommonServiceIf* handler) {
    delete handler;
}

void startServer() {
    std::string listenIp = bindAll ? "0.0.0.0" : vdrIp;

    // one thread per connection: the clients keep their connections open, a fixed
    // pool of 4 workers blocks any further client (e.g. a new transcoder stream)
    thriftServer = new TThreadedServer(
            std::make_shared<VdrPluginWebProcessorFactory>(std::make_shared<VdrPluginWebCloneFactory>()),
            std::make_shared<TServerSocket>(listenIp, vdrPort),
            std::make_shared<TLargeBufferedTransportFactory>(),
            std::make_shared<TBinaryProtocolFactory>());

    thriftServer->serve();
}

cRegularWorker::cRegularWorker() {
}

cRegularWorker::~cRegularWorker() {
}

void cRegularWorker::Stop() {
    m_waitCondition.Broadcast();  // wakeup the thread
    Cancel(10);                   // wait up to 10 seconds for thread was stopping
}

void cRegularWorker::Action() {
    m_mutex.Lock();
    int loopSleep = 500; // do this every 1/2 second

    while (Running()) {
        m_waitCondition.TimedWait(m_mutex, loopSleep);

        bool sendStatus = false;
        int64_t position = -1;
        int state = 0;

        {
            std::lock_guard<std::recursive_mutex> lock(playerMutex);
            if (WebOSDPage::Get() == nullptr && videoPlayer != nullptr) {
                releasePlayer();
            }

            if (videoPlayer != nullptr) {
                videoPlayer->GetStatus(position, state);
                sendStatus = true;
            }
        }

        if (hbbtvDeviceStatus != nullptr) {
            hbbtvDeviceStatus->CheckProgramme();
        }

        // tell the browser what is really displayed, the transparent video in the
        // browser runs independently (position, end of video, buffering)
        if (sendStatus && browserClient != nullptr) {
            browserClient->PlayerStatus(position, state);
        }
    }
}

cPluginWeb::cPluginWeb() {
    // Initialize any member variables here.
    // DON'T DO ANYTHING ELSE THAT MAY HAVE SIDE EFFECTS, REQUIRE GLOBAL
    // VDR OBJECTS TO EXIST OR PRODUCE ANY OUTPUT!
    currentTSFilename = nullptr;
    saveTS = false;
    bindAll = false;
}

cPluginWeb::~cPluginWeb() {
}

const char *cPluginWeb::CommandLineHelp() {
    return "  -c file,     --config=file configuration file sockets.ini\n"
           "  -f,          --fastscale   used opengl to scale images\n"
           "  -o,          --dummyosd    opens a dummy osd while playing videos\n"
           "  -s,          --savets      Saves all incoming ts streams\n"
           "  -b,          --bindall     bind the web server to all interfaces\n"
           "  -n,          --name        Menu entry name\n"
           "  -m,          --measure     Logs the time from a key to the OSD frame and OSD statistics\n";
}

bool cPluginWeb::ProcessArgs(int argc, char *argv[]) {
    static struct option long_options[] = {
            { "config",      required_argument, nullptr, 'c' },
            { "fastscale",   optional_argument, nullptr, 'f' },
            { "dummyosd",    optional_argument, nullptr, 'o' },
            { "savets",      optional_argument, nullptr, 's' },
            { "bindall",     optional_argument, nullptr, 'b' },
            { "name",        optional_argument, nullptr, 'n' },
            { "measure",     no_argument,       nullptr, 'm' },
            { nullptr }
    };

    int c, option_index = 0;
    std::string configFilename;

    while ((c = getopt_long(argc, argv, "c:fosbn:m", long_options, &option_index)) != -1)
    {
        switch (c)
        {
            case 'c':
                configFilename = std::string(optarg);
                break;

            case 'f':
                useOutputDeviceScale = true;
                break;

            case 'o':
                useDummyOsd = true;
                break;

            case 's':
                saveTS = true;
                break;

            case 'b':
                bindAll = true;
                break;

            case 'm':
                measureOsd = true;
                break;

            case 'n':
                MAINMENUENTRYALT = strdup(optarg);
                break;

            default:
                break;
        }
    }

    if (configFilename.empty()) {
        // set default
        // The package and the other two components use sockets.ini.
        // Keep the older singular path for unmanaged installations.
        configFilename = access("/etc/vdr/sockets.ini", R_OK) == 0
            ? "/etc/vdr/sockets.ini" : "/etc/vdr/socket.ini";
        isyslog("[vdrweb] Using default config file %s", configFilename.c_str());
    }

    if (!readConfiguration(configFilename.c_str())) {
        exit(-1);
    }

    return true;
}

bool cPluginWeb::Initialize() {
    // Initialize any background activities the plugin shall perform.
    MagickLib::InitializeMagickEx(nullptr, MAGICK_OPT_NO_SIGNAL_HANDER, NULL);

    return true;
}

bool cPluginWeb::Start() {
    // without a setup entry the command line option -f decides
    if (webSetup.deviceScale < 0) {
        webSetup.deviceScale = useOutputDeviceScale ? 1 : 0;
    }

    isyslog("[vdrweb] Start hbbtv url collector");
    hbbtvDeviceStatus = new cHbbtvDeviceStatus();

    isyslog("[vdrweb] Start Thrift Server on %s:%d", vdrIp.c_str(), vdrPort);
    std::thread t1(startServer);
    t1.detach();

    browserClient = new BrowserClient(browserIp, browserPort);
    transcoderClient = std::make_shared<TranscoderClient>(transcoderIp, transcoderPort);
    StartDownloadWatcher();

    {
        std::lock_guard<std::mutex> lock(aitMutex);
        acceptingAit = true;
    }
    VdrSuiteHbbtvRuntimeHooks runtimeHooks;
    runtimeHooks.nativeBusy = [] {
        std::lock_guard<std::recursive_mutex> lock(playerMutex);
        return WebOSDPage::IsOpen() || videoPlayer != nullptr;
    };
    runtimeHooks.scheduleLaunch =
        [](const std::string& sessionId, const std::string& channelId) {
            return queueVdrSuiteHbbtvUiCommand(
                VdrSuiteHbbtvUiCommandType::Launch,
                sessionId,
                channelId);
        };
    runtimeHooks.scheduleClose =
        [](const std::string& sessionId) {
            if (browserClient == nullptr ||
                !VdrSuiteHbbtvPresentationStore::BeginClose(
                    sessionId,
                    monotonicMilliseconds()))
            {
                return false;
            }

            if (!browserClient->LoadUrl(VDRSUITE_HBBTV_BLANK_PAGE))
            {
                VdrSuiteHbbtvPresentationStore::CancelClose(sessionId);
                return false;
            }

            return true;
        };
    runtimeHooks.closeConfirmation =
        [](const std::string& sessionId) {
            const VdrSuiteHbbtvRuntimeCloseConfirmation confirmation =
                VdrSuiteHbbtvPresentationStore::CloseConfirmation(
                    sessionId,
                    monotonicMilliseconds());

            if (confirmation ==
                VdrSuiteHbbtvRuntimeCloseConfirmation::Pending)
            {
                return confirmation;
            }

            if (!queueVdrSuiteHbbtvUiCommand(
                    VdrSuiteHbbtvUiCommandType::FinalizeClose,
                    sessionId))
            {
                return VdrSuiteHbbtvRuntimeCloseConfirmation::Pending;
            }

            return confirmation;
        };
    runtimeHooks.sendInput =
        [](const std::string&, const std::string& key) {
            return browserClient != nullptr && browserClient->ProcessKey(key);
        };
    vdrSuiteHbbtvRuntimeService =
        std::make_unique<VdrSuiteHbbtvRuntimeService>(
            std::move(runtimeHooks));

    regularWorker = std::make_unique<cRegularWorker>();
    regularWorker->Start();

    return true;
}

void cPluginWeb::Stop() {
    {
        std::lock_guard<std::mutex> lock(aitMutex);
        acceptingAit = false;
        backgroundAit.clear();
    }
    ReleaseBrowserChannel();
    // first everything that uses the clients, then the clients
    thriftServer->stop();
    VdrSuiteHbbtvPresentationStore::EndSession();
    VdrSuiteHbbtvMediaStore::EndSession();
    vdrSuiteHbbtvRuntimeService.reset();
    clearVdrSuiteHbbtvUiCommand();
    regularWorker->Stop();
    // Stop the switch worker before shutting down stream events.
    delete hbbtvDeviceStatus;
    hbbtvDeviceStatus = nullptr;

    StreamEventsShutdown();
    StopDownloadWatcher();
    WebOSDPage::ReleaseShm();

    BrowserClient *client = browserClient;
    browserClient = nullptr;
    delete client;
    transcoderClient.reset();

    if (currentTSDir != nullptr) {
        delete currentTSDir;
    }

    if (currentTSFilename != nullptr) {
        delete currentTSFilename;
    }
}

void cPluginWeb::Housekeeping() {
    // Perform any cleanup or other regular tasks.
}

void cPluginWeb::MainThreadHook() {
    // Perform actions in the context of the main program thread.
    // WARNING: Use with great care - see PLUGINS.html!
    cHbbtvHint::Process();
    SwitchChannelInMainThread();

    const VdrSuiteHbbtvUiCommand runtimeCommand =
        takeVdrSuiteHbbtvUiCommand(true);
    if (runtimeCommand.type ==
        VdrSuiteHbbtvUiCommandType::FinalizeClose) {
        VdrSuiteHbbtvPresentationStore::EndSession(
            runtimeCommand.sessionId);
        VdrSuiteHbbtvMediaStore::EndSession(
            runtimeCommand.sessionId);

        ReleaseBrowserChannel();
        // No local OSD was created and no physical video size was changed.
        return;
    }

    if (runtimeCommand.type == VdrSuiteHbbtvUiCommandType::Launch) {
        bool launched = false;
        // One CEF instance: do not displace a running native application.
        bool nativeBusy;
        {
            std::lock_guard<std::recursive_mutex> lock(playerMutex);
            nativeBusy = WebOSDPage::IsOpen() || videoPlayer != nullptr ||
                nextOsdCommand == REOPEN;
        }

        if (!nativeBusy && browserClient && vdrSuiteHbbtvRuntimeService &&
            vdrSuiteHbbtvRuntimeService->CanLaunch(runtimeCommand.sessionId, runtimeCommand.channelId)) {
            suiteBrowserDetached = true;
            VdrSuiteHbbtvPresentationStore::BeginSession(
                runtimeCommand.sessionId);
            VdrSuiteHbbtvMediaStore::BeginSession(
                runtimeCommand.sessionId);
            SendRenderParameters();
            launched = SelectBrowserChannel(runtimeCommand.channelId, true) &&
                vdrSuiteHbbtvRuntimeService->CanLaunch(runtimeCommand.sessionId, runtimeCommand.channelId) &&
                browserClient->RedButton(runtimeCommand.channelId);
            if (!launched) {
                ReleaseBrowserChannel();
                VdrSuiteHbbtvPresentationStore::EndSession(
                    runtimeCommand.sessionId);
                VdrSuiteHbbtvMediaStore::EndSession(
                    runtimeCommand.sessionId);
            }
        }
        else {
            isyslog(
                "[vdrweb] Reject stale VDR-Suite HbbTV launch: requested=%s",
                runtimeCommand.channelId.c_str());
        }

        if (vdrSuiteHbbtvRuntimeService != nullptr) {
            vdrSuiteHbbtvRuntimeService->CompleteLaunch(
                runtimeCommand.sessionId,
                launched);
        }

        if (!launched)
            dsyslog("[vdrweb] Suite HbbTV launch failed or native browser is busy");

        return;
    }

}

cString cPluginWeb::Active() {
    // Return a message string if shutdown should be postponed
    return nullptr;
}

time_t cPluginWeb::WakeupTime() {
    // Return custom wakeup time for shutdown script
    return 0;
}

static bool OpenDownloadMenu(OSD_COMMAND command) {
    nextOsdCommand = command;
    if (!cRemote::CallPlugin("web")) {
        nextOsdCommand = OPEN;
        return false;
    }
    return true;
}

std::shared_ptr<TranscoderClient> NewTranscoderClient() {
    return std::make_shared<TranscoderClient>(transcoderIp, transcoderPort);
}

std::shared_ptr<BrowserClient> NewBrowserClient() {
    return std::make_shared<BrowserClient>(browserIp, browserPort);
}

void OpenDownloads() {
    OpenDownloadMenu(DOWNLOAD_SELECT);
}

// the list was opened from the page of an application, which keeps running
static bool returnToApplication = false;

void OpenDownloadList() {
    {
        std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);
        WebOSDPage *page = WebOSDPage::Get();
        returnToApplication = page != nullptr && page->getCurrentOsdMode() == OSD;
    }

    OpenDownloadMenu(DOWNLOADS);
}

void ReturnFromDownloads() {
    bool player;
    {
        // another thread may delete the page (releasePlayer)
        std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);
        WebOSDPage *page = WebOSDPage::Get();
        player = page != nullptr && page->getCurrentOsdMode() == PLAYER;
    }

    if (player) {
        OpenDownloadMenu(SHOW_PLAYER_PAGE);
    } else if (returnToApplication) {
        returnToApplication = false;
        OpenDownloadMenu(REOPEN);
    }
}

const char *cPluginWeb::MainMenuEntry() {
    const char *entry = MAINMENUENTRYALT != nullptr ? MAINMENUENTRYALT : MAINMENUENTRY;

    std::string status = DownloadStatus();
    if (status.empty()) {
        return entry;
    }

    mainMenuEntry = cString::sprintf("%s (%s)", entry, status.c_str());
    return mainMenuEntry;
}

cOsdObject *cPluginWeb::DownloadMenu(int command) {
    {
        // another thread may delete the page (releasePlayer)
        std::lock_guard<std::recursive_mutex> lock(pixmap_mutex);
        WebOSDPage *page = WebOSDPage::Get();
        bool player = page != nullptr && page->getCurrentOsdMode() == PLAYER;

        if (command == SHOW_PLAYER_PAGE) {
            if (player) {
                page->Display();
            }
            return nullptr;
        }

        // the page of a video lies above the menu, it gives its OSD free
        if (player) {
            page->HideOsd();
        }
    }

    if (command == DOWNLOADS) {
        return new cMenuWebDownloads();
    }

    // the applications mostly show the broadcasts of the last days
    DownloadLookupType input;
    input.maxHeight = webSetup.DownloadMaxHeight();
    std::string channelId;
    {
        LOCK_CHANNELS_READ
        LOCK_SCHEDULES_READ
        const cChannel *currentChannel = Channels->GetByNumber(cDevice::CurrentChannel());
        if (currentChannel != nullptr) {
            input.channel = currentChannel->Name();
            channelId = *currentChannel->GetChannelID().ToString();

            const cSchedule *schedule = Schedules->GetSchedule(currentChannel);
            time_t now = time(nullptr);
            for (const cEvent *e = schedule != nullptr ? schedule->Events()->First() : nullptr; e != nullptr; e = schedule->Events()->Next(e)) {
                if (e->Title() != nullptr && e->StartTime() >= now - 8 * 24 * 3600 && e->StartTime() <= now) {
                    DownloadEpgEvent event;
                    event.title = e->Title();
                    event.start = e->StartTime();
                    input.epg.push_back(event);
                }
            }
        }
    }

    return new cMenuWebDownloadSelect(input, channelId);
}

cOsdObject *cPluginWeb::MainMenuAction() {
    dsyslog("[vdrweb] MainMenuAction: command = %d\n", (int)nextOsdCommand);

    // the application is started, the hint is not needed anymore
    cHbbtvHint::Hide();

    const VdrSuiteHbbtvUiCommand runtimeCommand =
        takeVdrSuiteHbbtvUiCommand(false);

    if (runtimeCommand.type ==
        VdrSuiteHbbtvUiCommandType::ResetPlayer) {
        if (nativeOutputBlocked())
            return nullptr;
        std::lock_guard<std::recursive_mutex> lock(playerMutex);
        if (videoPlayer != nullptr) {
            if (videoInfo != runtimeCommand.videoInfo) {
                releasePlayer();
                WebOSDPage* page = WebOSDPage::Create(useOutputDeviceScale, PLAYER);
                page->Display();
                videoPlayer = new VideoPlayer();
                page->SetPlayer(videoPlayer);
                cControl::Launch(page);
                cControl::Attach();
            } else {
                videoPlayer->ResetVideo();
            }
            videoPlayer->SetMse(runtimeCommand.mse);
            VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
        } else {
            esyslog("[vdrweb] Main-thread ResetVideo called, but videoPlayer is null");
        }
        videoInfo = runtimeCommand.videoInfo;
        return nullptr;
    }

    if (suiteOwnsBrowser())
        return nullptr;

    if (nextOsdCommand == DOWNLOADS || nextOsdCommand == DOWNLOAD_SELECT || nextOsdCommand == SHOW_PLAYER_PAGE) {
        OSD_COMMAND command = nextOsdCommand;
        nextOsdCommand = OPEN;
        return DownloadMenu(command);
    }

    if (nextOsdCommand == CLOSE) {
        nextOsdCommand = OPEN;

        if (useDummyOsd) {
            // instead of really closing the OSD, open a dummy OSD
            return new cDummyOsdObject();
        } else {
            // close OSD
            return nullptr;
        }
    }

    std::string channelId;
    {
        // not with the lock of the channels: the browser may answer slowly
        LOCK_CHANNELS_READ
        const cChannel *currentChannel = Channels->GetByNumber(cDevice::CurrentChannel());

        if (currentChannel == nullptr) {
            esyslog("[vdrweb] MainMenuAction: no current channel");
            nextOsdCommand = OPEN;
            return nullptr;
        }

        channelId = *currentChannel->GetChannelID().ToString();
    }

    if (suiteBrowserDetached && nextOsdCommand != REOPEN &&
        !SelectBrowserChannel(channelId, false)) return nullptr;
    suiteBrowserDetached = false;
    videoWindowClosed = false;

    // resolution and frame rate from the setup, the browser may have been restarted
    if (nextOsdCommand != REOPEN) {
        SendRenderParameters();
    }

    if (nextOsdCommand == OPEN && !browserClient->RedButton(channelId)) {
        // no OSD: it would only show an empty page, or the application of the last channel
        Skins.QueueMessage(mtInfo, browserClient->ping() ? tr("No HbbTV application on this channel") : tr("Browser not available"));
        return nullptr;
    }

    // the application shown again gets its window again, it doesn't send it a second time
    if (nextOsdCommand == REOPEN && closedVideoWindow.Width() > 0 && closedVideoWindow.Height() > 0) {
        lastVideoX = closedVideoWindow.X();
        lastVideoY = closedVideoWindow.Y();
        lastVideoWidth = closedVideoWindow.Width();
        lastVideoHeight = closedVideoWindow.Height();
        VideoPlayer::SetVideoSize(lastVideoX, lastVideoY, lastVideoWidth, lastVideoHeight);
    }
    closedVideoWindow = cRect::Null;

    WebOSDPage* page = WebOSDPage::Create(useOutputDeviceScale, OSD);

    // OPEN started the application above, REOPEN shows the current page again
    if (nextOsdCommand == URL) {
        browserClient->StartApplication(channelId, "URL", param_userAgent, param_referrer, param_cookie, param_url);
    } else if (nextOsdCommand == MAIN) {
        browserClient->StartApplication(channelId, "MAIN", param_userAgent, param_referrer, param_cookie, "");
    } else if (nextOsdCommand == M3U) {
        browserClient->StartApplication(channelId, "M3U", param_userAgent, param_referrer, param_cookie, param_m3uContent);
    }

    nextOsdCommand = OPEN;

    return page;
}

cMenuSetupPage *cPluginWeb::SetupMenu() {
    return new cMenuSetupWeb();
}

bool cPluginWeb::SetupParse(const char *Name, const char *Value) {
    if (!strcasecmp(Name, "HbbtvHint")) {
        hbbtvHintSetup.enabled = atoi(Value);
    } else if (!strcasecmp(Name, "HbbtvHintDuration")) {
        hbbtvHintSetup.duration = constrain(atoi(Value), 1, 60);
    } else if (!strcasecmp(Name, "HbbtvHintPosition")) {
        hbbtvHintSetup.position = constrain(atoi(Value), 0, 3);
    } else if (!strcasecmp(Name, "Resolution")) {
        webSetup.resolution = constrain(atoi(Value), 0, 4);
    } else if (!strcasecmp(Name, "DeviceScale")) {
        // overrides the command line option -f
        webSetup.deviceScale = atoi(Value) ? 1 : 0;
        useOutputDeviceScale = webSetup.deviceScale;
    } else if (!strcasecmp(Name, "FrameRate")) {
        webSetup.frameRate = constrain(atoi(Value), 0, 4);
    } else if (!strcasecmp(Name, "Mse")) {
        webSetup.mse = atoi(Value) ? 1 : 0;
    } else if (!strcasecmp(Name, "ZdfQuirks")) {
        webSetup.zdfQuirks = atoi(Value) ? 1 : 0;
    } else if (!strcasecmp(Name, "AutoClose")) {
        int seconds = constrain(atoi(Value), 0, 60);
        webSetup.autoClose = seconds > 0 && seconds < 5 ? 5 : seconds;
    } else if (!strcasecmp(Name, "DownloadRate")) {
        webSetup.downloadRate = constrain(atoi(Value), 0, 1000);
    } else if (!strcasecmp(Name, "DownloadQuality")) {
        webSetup.downloadQuality = constrain(atoi(Value), 0, 2);
    } else if (!strcasecmp(Name, "DownloadReserve")) {
        webSetup.downloadReserve = constrain(atoi(Value), 0, 1000);
    } else if (!strcasecmp(Name, "DownloadParallel")) {
        webSetup.downloadParallel = constrain(atoi(Value), 1, 10);
    } else if (!strcasecmp(Name, "OsdSharedMemory")) {
        webSetup.osdSharedMemory = atoi(Value) != 0;
    } else if (!strcasecmp(Name, "DownloadsKey")) {
        webSetup.downloadsKey = constrain(atoi(Value), 0, 12);
    } else if (!strcasecmp(Name, "DownloadRecording")) {
        webSetup.downloadRecording = constrain(atoi(Value), 0, 1);
    } else if (!strcasecmp(Name, "RecordingLifetime")) {
        webSetup.recordingLifetime = constrain(atoi(Value), 0, MAXLIFETIME);
    } else {
        return false;
    }

    return true;
}

bool cPluginWeb::Service(const char *Id, void *Data = nullptr) {
    if (Id && !strcmp(Id, VDRWEB_HBBTV_RECEIVER_V1))
        return Data && BindBackgroundAit(*static_cast<VdrWebHbbtvReceiverV1 *>(Data));
    if (Id != nullptr &&
        strcmp(Id, VDRWEB_SERVICE_HBBTV_DISCOVERY_V1) == 0) {
        if (Data == nullptr)
            return false;

        return VdrSuiteHbbtvDiscoveryStore::Read(
            *static_cast<VdrWebHbbtvDiscoveryV1 *>(Data));
    }

    if (Id != nullptr &&
        strcmp(Id, VDRWEB_SERVICE_HBBTV_RUNTIME_V1) == 0) {
        if (Data == nullptr || vdrSuiteHbbtvRuntimeService == nullptr)
            return false;

        return vdrSuiteHbbtvRuntimeService->Handle(
            *static_cast<VdrWebHbbtvRuntimeV1 *>(Data));
    }

    if (Id != nullptr &&
        strcmp(Id, VDRWEB_SERVICE_HBBTV_PRESENTATION_V2) == 0) {
        if (Data == nullptr)
            return false;

        return VdrSuiteHbbtvPresentationStore::Read(
            *static_cast<VdrWebHbbtvPresentationV2 *>(Data));
    }

    if (Id != nullptr &&
        strcmp(Id, VDRWEB_SERVICE_HBBTV_MEDIA_V1) == 0) {
        if (Data == nullptr)
            return false;

        return VdrSuiteHbbtvMediaStore::Read(
            *static_cast<VdrWebHbbtvMediaV1 *>(Data));
    }

    param_url = "";
    param_m3uContent = "";
    param_userAgent = "";
    param_referrer = "";
    param_cookie = "";

    if (! Data) {
        // There exists no service without data
        return false;
    }

    if (strcmp(Id, "WebApp-Main-v1.0") == 0) {
        WebApp_Main_v1_0 *sc = (WebApp_Main_v1_0*)Data;
        nextOsdCommand = MAIN;
        cRemote::CallPlugin("web");

        param_userAgent = sc->userAgent;
        param_referrer = sc->referrer;
        param_cookie = sc->cookie;

        return true;
    }

    if (strcmp(Id, "WebApp-M3U-v1.0") == 0) {
        WebApp_M3U_v1_0 *sc = (WebApp_M3U_v1_0*)Data;
        nextOsdCommand = M3U;

        param_m3uContent = sc->m3uContent;
        param_userAgent = sc->userAgent;
        param_referrer = sc->referrer;
        param_cookie = sc->cookie;

        cRemote::CallPlugin("web");
        return true;
    }

    if (strcmp(Id, "WebApp-Url-v1.0") == 0) {
        WebApp_Url_v1_0 *sc = (WebApp_Url_v1_0*)Data;
        nextOsdCommand = URL;

        param_url = sc->url;
        param_userAgent = sc->userAgent;
        param_referrer = sc->referrer;
        param_cookie = sc->cookie;

        cRemote::CallPlugin("web");
        return true;
    }

    return false;
}

const char **cPluginWeb::SVDRPHelpPages() {
    static const char *HelpPages[] = {
        "DOWNLOADS\n"
        "    Open the list of the downloads.",
        nullptr
    };
    return HelpPages;
}

cString cPluginWeb::SVDRPCommand(const char *Command, const char *Option, int &ReplyCode) {
    if (strcasecmp(Command, "DOWNLOADS") == 0) {
        if (OpenDownloadMenu(DOWNLOADS)) {
            return "Downloads opened";
        }
        ReplyCode = 550;
        return "Another plugin call is pending";
    }

    return nullptr;
}

bool cPluginWeb::readConfiguration(const char* configFile) {
    // check at first if configFile really exists
    struct stat path_stat;
    stat(configFile, &path_stat);
    if (!S_ISREG(path_stat.st_mode)) {
        esyslog("[vdrweb] Unable to read config file: %s. Reason: %s", configFile, strerror(errno));
        return false;
    }

    mINI::INIFile file(configFile);
    mINI::INIStructure ini;
    auto result = file.read(ini);

    if (!result) {
        esyslog("[vdrweb] Unable to read config file: %s", configFile);
        return false;
    }

    try {
        browserIp = ini["browser"]["http_ip"];
        if (browserIp.empty()) {
            esyslog("[vdrweb] http ip (browser) not found");
            return false;
        }

        std::string tmpBrowserPort = ini["browser"]["http_port"];
        if (tmpBrowserPort.empty()) {
            esyslog("[vdrweb] http port (browser) not found");
            return false;
        }

        transcoderIp = ini["transcoder"]["http_ip"];
        if (transcoderIp.empty()) {
            esyslog("[vdrweb] http ip (transcoder) not found");
            return false;
        }

        std::string tmpTranscoderPort = ini["transcoder"]["http_port"];
        if (tmpTranscoderPort.empty()) {
            esyslog("[vdrweb] http port (transcoder) not found");
            return false;
        }

        vdrIp = ini["vdr"]["http_ip"];
        if (vdrIp.empty()) {
            esyslog("[vdrweb] http ip (vdr) not found");
            return false;
        }

        std::string tmpVdrPort = ini["vdr"]["http_port"];
        if (tmpVdrPort.empty()) {
            esyslog("[vdrweb] http port (vdr) not found");
            return false;
        }

        browserPort = std::stoi(tmpBrowserPort);
        transcoderPort = std::stoi(tmpTranscoderPort);
        vdrPort = std::stoi(tmpVdrPort);
    } catch (...) {
        esyslog("[vdrweb] configuration error. aborting...");
        return false;
    }

    return true;
}

VDRPLUGINCREATOR(cPluginWeb); // Don't touch this!
