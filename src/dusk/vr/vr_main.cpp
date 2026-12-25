// vr_main.cpp
// Game loop integration for the Dusklight VR mod.
//
// Built against the real APIs in vr_swing_detector.hpp, vr_link_visibility.hpp,
// and vr_stereo_render.hpp (vr_combat::, vr_link::, vr_render:: namespaces) --
// not guessed names. Items marked TODO depend on vr_xr_bootstrap.hpp internals
// (grip/view XrSpace handles) or on the m_Do_main.cpp integration points
// (aurora_begin_frame/aurora_end_frame call sites, confirmed swapchain format)
// that haven't been shown yet.
//
// Also requires edits to src/m_Do/m_Do_main.cpp to call dusk::vr::startup()
// once at init and dusk::vr::tick() from the main loop each frame -- see
// VR_MOD_HANDOFF_2.md. Neither call site exists yet.

#include <openxr/openxr.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <dolphin/pad.h>  // PADStatus, PADSetVirtualStatus/PADClearVirtualStatus -- gameplay controller input

#include "SSystem/SComponent/c_API_graphic.h"  // cAPIGph_Painter
#include "SSystem/SComponent/c_math.h"          // cM_atan2s -- getHeadMoveAngleS()
#include "m_Do/m_Do_controller_pad.h"            // mDoCPd_c::getSubStickX -- real physical gamepad C-stick
#include "m_Do/m_Do_graphic.h"                  // mDoGph_gInf_c::captureHudBillboard
#include "d/d_meter2_info.h"                    // dMeter2Info_getWindowStatus -- HUD on Left Arm gating
#include "d/actor/d_a_horse.h"                  // daHorse_c -- Turn With Epona
#include "f_pc/f_pc_manager.h"                  // fpcM_DrawIterater, fpcM_Draw
#include "dusk/game_clock.h"                    // dusk::game_clock::FrameTiming
#include "dusk/interp/material.h" // replay_models_for_current_view()
#include "dusk/config.hpp"                      // dusk::config::save() (view-toggle chord)
#include "dusk/settings.h"                      // dusk::getSettings().game.vrDesktopMirror
#include "dusk/logging.h"                       // DuskLog
#include <aurora/lib/window.hpp>                // aurora::window::get_window_size -- one-eye mirror crop
#include <aurora/lib/thread.hpp>                // aurora::thread::native_thread_id_for -- Quest thread hints
#if defined(__ANDROID__)
#include <unistd.h>                             // gettid()
#endif
#include <aurora/lib/logging.hpp>               // aurora::Module, see VrLog below -- dusk/logging.h's
                                                 // own DuskLog moved to borealis::Log in 2.0 and no
                                                 // longer pulls this in transitively the way it used to
#include "dusk/ui/ui.hpp"                       // dusk::ui::any_document_visible() -- VR menu billboard gating

#include "dusk/vr/vr_xr_bootstrap.hpp"
#include "dusk/vr/vr_stereo_render.hpp"         // vr_render::
#include "dusk/vr/vr_swing_detector.hpp"        // vr_combat::
#include "dusk/vr/vr_link_visibility.hpp"       // vr_link::
#include "dusk/vr/vr_smooth_turn.hpp"           // dusk::vr::updateSmoothTurn/getSmoothTurnYawRad
#include "dusk/vr/vr_xr_submit.hpp"             // dusk::vr::Session
#include "dusk/vr/vr_menu_gamepad.hpp"          // dusk::vr::ensureVrMenuGamepadAttached, etc.
#include "dusk/vr/vr_main.hpp"

// TEMP DIAGNOSTIC (VR black-screen-after-save investigation): plain,
// unmangled, non-namespaced global mirroring g_renderedToHeadsetThisFrame
// below, purely so it can be used as a Visual Studio conditional-breakpoint
// expression from OTHER translation units (extern/aurora's GXFrameBuffer.cpp)
// without fighting anonymous-namespace name mangling in the debugger's
// expression evaluator.
extern "C" bool g_duskVRRenderingToHeadset = false;
// TEMP DIAGNOSTIC (VR heat-wave "floating portal" investigation): unlike
// g_duskVRRenderingToHeadset above (only true during the narrow per-eye
// draw window inside tick(), which runs AFTER game-logic update in the
// frame), this stays true for the whole VR session lifetime (mirrors
// isActive()/g_session != nullptr). Particle spawn calls happen during
// actor update, not draw, so gating a spawn-time log on the per-eye flag
// risks a several-frame lag or missing the window entirely depending on
// update/draw ordering -- this is the reliable one to gate spawn-time
// diagnostics on. extern "C" for the same reason as above: usable from
// other translation units without namespace/mangling issues.
extern "C" bool g_duskVRSessionActive = false;
// TEMP DIAGNOSTIC (VR water-black investigation): which eye (0=left,
// 1=right) is currently being drawn, set right before beginEye() each
// iteration of the per-eye loop below. Same extern "C" pattern as
// g_duskVRRenderingToHeadset, for the same reason (usable from
// extern/aurora's gx.cpp without namespace/mangling issues).
extern "C" uint32_t g_duskVRCurrentEyeIndex = 0;
// NEW this session (minimap black-screen investigation): unlike
// g_duskVRRenderingToHeadset above -- which, despite its old comment
// claiming otherwise, is actually true for the ENTIRE tick() call once a
// gameplay view is ready, not just within an open eye pass -- this is true
// ONLY between a given beginEye() and its matching endEye(). Needed because
// some render-to-texture systems (the minimap/map-screen's own
// GXCreateFrameBuffer pass, d_map_path.cpp's dRenderingMap_c::renderingMap())
// are safe to run in the window AFTER isViewReady() but BEFORE the per-eye
// loop opens an eye's protected offscreen pass (same safe window
// captureHudBillboard() already uses), but NOT safe while nested inside an
// actual open eye pass -- g_duskVRRenderingToHeadset can't distinguish those
// two cases, only this can.
extern "C" bool g_duskVREyePassOpen = false;
extern "C" bool g_duskVRScreenModePassOpen = false;

// Per-eye image size actually rendered/submitted this session: the runtime's
// recommended size scaled by game.vrRenderScale (see startup()). Every
// per-frame size in tick()/submitFrame() derives from these two.
static uint32_t g_eyeImageWidth = 0;
static uint32_t g_eyeImageHeight = 0;

// XR_FB_display_refresh_rate entry points, copied from the Bootstrap in
// startup() (nullptr when the runtime doesn't advertise the extension), and
// the game.vrDisplayRefreshRate value last applied (-1 = not yet).
static PFN_xrEnumerateDisplayRefreshRatesFB g_enumerateDisplayRefreshRates = nullptr;
static PFN_xrRequestDisplayRefreshRateFB g_requestDisplayRefreshRate = nullptr;
static int g_appliedDisplayRefreshRateSetting = -1;
// XR_FB_composition_layer_settings available this session (Super Resolution).
static bool g_hasLayerSettings = false;

namespace dusk::vr {

namespace {
// Real, persistent logging (goes to the AppData log file every user gets
// for free, unlike OutputDebugStringA -- which only exists at all with a
// debugger attached, and is what the rest of this file's TEMP DIAGNOSTIC
// comments use instead). Scoped to genuinely rare, event-driven call sites
// only (startup outcome, session-state transitions) -- NEVER called from
// the per-eye render path. See dusk/logging.cpp's WriteLogLine(): every
// call does a synchronous fflush() to disk under a mutex, which is cheap
// at "once per startup" / "once per state change" rates but would be a
// real, measurable frame-time cost (and a stutter/stall risk from disk
// I/O) if it were ever called every VR frame.
static aurora::Module VrLog("dusk::vr");

Session* g_session = nullptr;
std::unique_ptr<Session> g_ownedSession;  // vr_main.cpp owns the Session; g_session just points to it
// RIGHT hand -> R (shield bash), added 2026-08-13 per explicit user request
// ("if you thrust the right controller it should press R basically, as R
// is shield bash"). This is the same infra originally drafted 2026-08-03
// as a right-hand SWORD-swing attempt (deferred, never wired -- see the
// left-hand swing gesture's own comment below for that history) --
// repurposed here for its actually-requested use rather than left dead.
// Started from g_leftSwing's own FINAL, six-round-tuned values (below)
// rather than SwingDetector's untested class defaults -- a thrust and a
// swing are physically the same character of gesture (a deliberate fast
// hand motion) on the same hardware/runtime, so reusing already-proven-good
// numbers is a much better starting point than guessing blind a second
// time. Untested for THIS gesture specifically though -- a stab may turn
// out to want a shorter minSwingDistance (less travel than a full sword
// swing) or a different triggerSpeed; retune with real
// [dusk::vr::swingdiag]-style data if the user reports it's off, same
// workflow as the sword gesture's own six rounds.
vr_combat::SwingDetector g_rightThrust = [] {
    vr_combat::SwingDetector d;
    d.triggerSpeed = 2.2f;
    d.resetSpeed = 0.4f;
    d.minSwingDistance = 0.12f;
    d.cooldownSec = 0.0;
    return d;
}();

// Physical Boomerang throw. Same starting numbers as the shield-bash thrust,
// also a quick deliberate hand motion; untested for this gesture.
vr_combat::SwingDetector g_boomerangThrow = [] {
    vr_combat::SwingDetector d;
    d.triggerSpeed = 2.2f;
    d.resetSpeed = 0.4f;
    d.minSwingDistance = 0.12f;
    d.cooldownSec = 0.0;
    return d;
}();

// Physical Bottle: swinging the empty bottle (left hand). A bit gentler than
// a sword swing, since you're scooping; untested.
vr_combat::SwingDetector g_bottleSwing = [] {
    vr_combat::SwingDetector d;
    d.triggerSpeed = 2.0f;
    d.resetSpeed = 0.4f;
    d.minSwingDistance = 0.15f;
    d.cooldownSec = 0.0;
    return d;
}();

// LEFT hand -> B (attack), wired below -- sword is Link's LEFT hand
// (section 16 of vr-mod-notes), so a swing of the hand actually holding the
// sword is the physically-intuitive gesture for this, unlike the deferred
// right-hand attempt above.
//
// TUNED 2026-08-05, ROUND 2 (real [dusk::vr::swingdiag] capture analyzed --
// see git history/vr-mod-notes for the full log breakdown, not repeated
// here). Round 1 (triggerSpeed=1.4/resetSpeed=0.4/minSwingDistance=0.08,
// user feedback "technically worked but very unresponsive" on the
// untouched 2.5/0.8/0.15 defaults) turned out to be tuned TOO far down:
// the captured log showed one frame of ordinary "hold the controller
// neutrally and turn around" movement hitting 1.44 m/s -- just over
// round 1's 1.4 m/s trigger -- firing a spurious attack (confirms the
// "swings when I move normally" report). The dt source itself (predDt vs.
// pacing.dt, logged side by side specifically to
// check this) tracked each other almost exactly throughout that phase, so
// this was a plain threshold problem, not a timing/jitter bug. The SAME
// capture's real-swing phase logged 13 separate triggers (speeds ~1.5 up
// to ~17 m/s) against only ~5 visible in-game sword swings -- likely
// Link's own attack-animation lock absorbing extra virtual B-presses
// (same as mashing the real button), not under-detection, so round 2 only
// raises thresholds (to comfortably clear the observed 1.44 m/s false-
// positive peak with real margin) rather than trying to make it MORE
// sensitive. resetSpeed/cooldownSec also nudged up to reduce the chance of
// one continuous swing motion dipping-and-re-arming into a double count.
// Tuned here rather than in the shared header so g_rightThrust (or any
// future user of SwingDetector) isn't silently affected by tuning specific
// to this one gesture.
//
// ROUND 4 (2026-08-13) -- user report "missed swings (real swings don't
// register)" after round 3 (see history above). A fresh
// [dusk::vr::swingdiag] capture (227 samples) showed this WASN'T a
// triggerSpeed problem -- the vast majority of samples with speed well
// above 2.2 m/s (many in the 3-7+ m/s range, dozens of them) simply never
// triggered. Cross-checked against SwingDetector::update()'s actual logic
// (vr_swing_detector.hpp): canFire_ only resets once speed drops to AT OR
// BELOW resetSpeed -- a hard one-shot re-arm gate, not a decaying window.
// During a real multi-swing test, hand speed only briefly dips (if at all)
// between individual swings, so round 3's resetSpeed=0.7 m/s left the
// detector "stuck" not-armed through most of a continuous flurry --
// directly confirmed in the capture (e.g. one stretch: a real trigger at
// speed 2.48 m/s, then SIX consecutive high-speed samples up to 6.4 m/s
// all logged TRIGGERED=0, before it finally re-armed ~650ms later). This
// is the opposite failure mode from round 2's original "one continuous
// swing double-counts" concern that motivated raising resetSpeed in the
// first place -- but cooldownSec (a hard TIME lockout, unchanged at 0.15s)
// already covers that same concern independently, so lowering resetSpeed
// back down doesn't require also touching cooldownSec. triggerSpeed/
// minSwingDistance are untouched -- no evidence in this capture that
// either is currently a problem (neutral-movement speeds stayed
// comfortably under ~1.1 m/s against the 2.2 m/s trigger).
vr_combat::SwingDetector g_leftSwing = [] {
    vr_combat::SwingDetector d;
    d.triggerSpeed = 2.2f;        // round 1: 1.4 (too low -- false-fired at 1.44
                                    // during ordinary movement); default: 2.5
    d.resetSpeed = 0.4f;          // round 4: back down from round 3's 0.7,
                                    // which was confirmed (by capture) to leave
                                    // the detector stuck not-armed through most
                                    // of a real multi-swing flurry; round 1: 0.4
                                    // (same value, now re-derived from evidence
                                    // rather than the original guess); default: 0.8
    d.minSwingDistance = 0.12f;   // round 1: 0.08; default: 0.15
    d.cooldownSec = 0.0;          // round 5 (2026-08-13): disabled per explicit
                                    // user request, to test whether it's capping
                                    // how fast real swings can chain vs. only
                                    // ever blocking one-swing double-counts.
                                    // resetSpeed's own hysteresis (must drop to
                                    // 0.4 m/s before re-arming) still guards
                                    // against a single continuous swing firing
                                    // twice, so this isn't fully unguarded --
                                    // just removes the additional flat time
                                    // floor on top of that. round 1/default: 0.12;
                                    // round 2-4: 0.15
    return d;
}();

// NEW this session: needed so tick()'s event pump (below) can call
// xrPollEvent without needing Session to expose its private instance_.
// Set once in startup() alongside g_ownedSession.
XrInstance g_xrInstance = XR_NULL_HANDLE;

// FIXED this session ("Link's movement isn't relative to the headset, like
// a flatscreen camera is still steering it" -- user report, confirmed
// accurate): daAlink_c's mMoveAngle (d_a_alink.cpp) used to be built from
// dCam_getControledAngleY() -- the flatscreen third-person camera's own
// angle, driven by the base game's normal auto-follow camera logic, with
// zero relationship to which way the player's actual head is turned --
// plus only the VR smooth-turn stick's yaw contribution added on top
// (section 15 of vr-mod-notes). Physically turning your head without
// touching the stick therefore never changed which way "forward" on the
// movement stick walked Link. This is the real, undamped game-world yaw
// the player's head is currently facing (including the smooth-turn
// offset -- see computeHeadWorldForward()'s own comment), computed once
// per frame in tick() below and read by d_a_alink.cpp via
// getHeadMoveAngleS(), replacing dCam_getControledAngleY() entirely as
// the VR movement-direction basis rather than only patching stick-turn on
// top of it. Deliberately undamped (unlike the HUD's own
// g_hudSmoothedWorldForward) -- movement direction should track head
// rotation immediately, not lag.
s16 g_headMoveAngleS = 0;
// World-space head forward (tilted with the play space), same frame as above.
cXyz g_headWorldForward(0.f, 0.f, 1.f);

// Real right-controller-pointing aim yaw/pitch -- see getControllerAimAngles()'s
// own declaration comment (vr_main.hpp). Computed once per frame in tick(),
// same pattern/reasoning as g_headMoveAngleS above.
s16 g_controllerAimYawS = 0;
s16 g_controllerAimPitchS = 0;
// Same from the left controller's aim pose.
s16 g_controllerAimLeftYawS = 0;
s16 g_controllerAimLeftPitchS = 0;
// Right controller aim direction (game world), for the physical bow's arrow line.
vr_link::Vec3f g_rightAimForward{0.f, 0.f, 1.f};
vr_link::Vec3f g_leftAimForward{0.f, 0.f, 1.f};

// HMD-based aim pitch -- see getHeadAimAngles()'s own declaration comment
// (vr_main.hpp). Yaw reuses g_headMoveAngleS directly (identical formula,
// same headForward vector -- no reason to keep a second copy), so only
// pitch needs its own storage here.
s16 g_headAimPitchS = 0;

// ROOT-CAUSED this session ("VR stops updating after creating a save file"):
// true once xrBeginSession() has actually succeeded and false once the
// runtime has told us to stop (XR_SESSION_STATE_STOPPING) -- distinct from
// g_session being null, which now only happens on genuine teardown
// (EXITING/LOSS_PENDING). Lets tick() keep polling events and resume
// rendering when READY comes back around, instead of the old behaviour of
// nulling g_session on STOPPING and never touching the session again.
bool g_sessionRunning = false;

// TEMP DIAGNOSTIC (VR black-screen-after-save investigation continued --
// pacing.is_interpolating stayed true throughout, ruling that theory out).
// Logs the reason tick() took each frame ONLY when it changes from the
// previous frame, so a single test run pinpoints exactly which exit path
// starts firing persistently once the headset goes black after a save,
// without spamming every frame in the common/expected case.
const char* g_lastTickReason = "";
void logTickReasonOnChange(const char* reason) {
    if (std::strcmp(g_lastTickReason, reason) == 0) {
        return;
    }
    g_lastTickReason = reason;
    char msg[128];
    duskVrSnprintf(msg, sizeof(msg), "[dusk::vr::tick] reason -> %s\n", reason);
    duskVrLog(msg);
}

// NEW this session: backs isRenderingToHeadset(). tick() has several early-
// return paths (no session, session just went STOPPING/EXITING, xrWaitFrame/
// xrBeginFrame failure, shouldRender==false, no ready gameplay view) where it
// submits an empty XR frame or does nothing at all -- none of those actually
// draw stereo eyes. Reset to false at the top of every tick() call and only
// set true right before the per-eye draw loop runs, so the flag always
// reflects what actually happened THIS frame, not a stale previous value.
bool g_renderedToHeadsetThisFrame = false;

// NEW this session: carries per-frame state from tick() across the gap to
// submitFrame() (called separately, after m_Do_main.cpp's aurora_end_frame()
// -- see submitFrame()'s own comment for why the split exists). Only
// meaningful when g_hasPendingFrameSubmit is true; tick() sets both, and
// submitFrame() clears the flag once it's consumed them.
bool g_hasPendingFrameSubmit = false;
struct PendingEyeReadback {
    // NEW this session (VR_MOD_HANDOFF_10 follow-up, option (c)): false
    // when endEye() returned an empty ResolvedTargets (foreign pass
    // substitution detected -- see vr_stereo_render.hpp's endEye()
    // comment). submitFrame() skips readbackEyeCopy() for any eye where
    // this is false, since encodeEyeCopy() was never called for it this
    // frame either -- there's nothing new in its readback buffer to
    // upload, and the swapchain image simply keeps last frame's content
    // for that eye rather than showing corrupt/wrong-sized data.
    bool valid = false;
    uint32_t eyeIndex = 0;
    uint32_t swapchainIndex = 0;
    uint32_t eyeWidth = 0;
    uint32_t eyeHeight = 0;
    uint32_t dstXOffset = 0;
    // Width of the whole swapchain image this entry's copy is part of --
    // what submitFrame()'s once-per-frame whole-image copies (the D3D12
    // intermediate copy, the Vulkan shared-image blit) are sized with.
    // Two-pass: eyeWidth * 2 (one entry per eye half). Single-pass stereo:
    // eyeWidth itself, since that entry already IS the whole double-wide
    // image.
    uint32_t fullWidth = 0;
};
struct PendingFrameSubmit {
    std::vector<PendingEyeReadback> eyes;
    std::vector<XrCompositionLayerProjectionView> projViews;
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    XrSpace base = XR_NULL_HANDLE;
    uint32_t viewCount = 0;
    // Space warp (XR_FB_space_warp): true when tick() pushed a
    // motion-vector pass this frame; submitFrame() then chains
    // spaceWarpInfo[eye] onto projViews[eye] once the XR-side copies are
    // confirmed recorded. Fixed-size (not a vector) so the chained
    // pointers are stable.
    bool spaceWarp = false;
    XrCompositionLayerSpaceWarpInfoFB spaceWarpInfo[2] = {{XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB},
                                                          {XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB}};
    XrPosef spaceWarpDeltaPose{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    float spaceWarpNearZ = 0.f;
    float spaceWarpFarZ = 0.f;
};
PendingFrameSubmit g_pendingSubmit;


// FIXED this session: these now come from real xrCreateActionSpace calls
// (vr_xr_bootstrap.hpp's createHandActionSet()/attachAndCreateHandSpaces(),
// called from startup() below) instead of staying XR_NULL_HANDLE forever --
// same fix pattern already applied to g_viewSpace. g_handActionSet must be
// synced via xrSyncActions() once per frame (tick(), right before these
// spaces are located) for their poses to update at all.
XrSpace g_rightGripSpace = XR_NULL_HANDLE;
XrSpace g_leftGripSpace = XR_NULL_HANDLE;
// NEW (rotation-calibration follow-up): aim-pose action spaces, alongside
// the grip spaces above -- see vr_xr_bootstrap.hpp's HandActions::
// aimPoseAction comment for why. Located every frame the same way the grip
// spaces are, purely for calibration logging right now (not fed into
// buildHandMtx()/the actual draw pose).
XrSpace g_rightAimSpace = XR_NULL_HANDLE;
XrSpace g_leftAimSpace = XR_NULL_HANDLE;
XrSpace g_viewSpace = XR_NULL_HANDLE;
XrActionSet g_handActionSet = XR_NULL_HANDLE;

// NEW (gameplay controller input, 2026-08-03): the button/axis actions
// created alongside the pose actions above (see vr_xr_bootstrap.hpp's
// HandActions), plus the left/right subaction paths needed to query each
// hand's state out of them. Synced by the same xrSyncActions() call as the
// pose actions (same action set) -- see tick()'s per-frame sync below.
XrAction g_triggerValueAction = XR_NULL_HANDLE;
XrAction g_squeezeValueAction = XR_NULL_HANDLE;
XrAction g_thumbstickAction = XR_NULL_HANDLE;
XrAction g_primaryClickAction = XR_NULL_HANDLE;
XrAction g_secondaryClickAction = XR_NULL_HANDLE;
XrAction g_menuClickAction = XR_NULL_HANDLE;
// NEW (2026-08-04, per explicit user request "make the right stick click
// the pause menu"): right thumbstick click, additionally OR'd into
// PAD_BUTTON_START in tick() below -- see vr_xr_bootstrap.hpp's
// HandActions::stickClickAction.
XrAction g_stickClickAction = XR_NULL_HANDLE;
XrAction g_hapticAction = XR_NULL_HANDLE;
XrPath g_leftHandPath = XR_NULL_PATH;
XrPath g_rightHandPath = XR_NULL_PATH;
// Standard gamepad controls (Steam Frame) -- see vr_xr_bootstrap.hpp's
// HandActions::Gamepad and frameProfilePath.
vr_xr::HandActions::Gamepad g_gamepadActions;
XrPath g_frameProfilePath = XR_NULL_PATH;

vr_render::HandDrawState g_handDrawState;

// NEW this session. Root cause of the startup() hang: xrCreateSession()
// alone does not start a session per the OpenXR spec -- the runtime must
// deliver an XrEventDataSessionStateChanged event with state READY via
// xrPollEvent before xrBeginSession() is legal to call. No event pump
// existed anywhere in this codebase before now, so nothing was ever
// polling for that event; downstream calls (createSwapchain succeeding is
// plausible, but xrWaitFrame in tick() would then block forever waiting on
// a session that was never begun) had no way to make progress.
//
// Bounded (kMaxAttempts * ~16ms sleep, so a few seconds) rather than a true
// infinite wait: a runtime that genuinely never sends READY should surface
// as a diagnosable startup() failure, not hang the process again under a
// different disguise.
bool waitForSessionReadyAndBegin(XrInstance instance, XrSession session) {
    constexpr int kMaxAttempts = 300;  // ~5s at the 16ms sleep below
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        const XrResult result = xrPollEvent(instance, &event);

        if (result == XR_SUCCESS) {
            if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                const auto& stateEvent =
                    *reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);

                char msg[128];
                duskVrSnprintf(msg, sizeof(msg),
                            "[dusk::vr::startup] session state -> %d\n",
                            static_cast<int>(stateEvent.state));
                duskVrLog(msg);
                // Event-driven (only fires when the runtime actually sends
                // a state change, at most a handful of times during
                // startup) -- cheap enough for real DuskLog, unlike a
                // per-frame call would be.
                VrLog.info("startup: session state -> {}", static_cast<int>(stateEvent.state));

                if (stateEvent.state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo beginInfo{XR_TYPE_SESSION_BEGIN_INFO};
                    beginInfo.primaryViewConfigurationType =
                        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    return XR_SUCCEEDED(xrBeginSession(session, &beginInfo));
                }
                if (stateEvent.state == XR_SESSION_STATE_LOSS_PENDING ||
                    stateEvent.state == XR_SESSION_STATE_EXITING) {
                    // Runtime is telling us to give up before we ever got
                    // going -- don't keep waiting for a READY that won't come.
                    return false;
                }
            }
            // Other event types (reference space change pending, instance
            // loss pending, etc.) intentionally ignored here -- this is just
            // the startup gate. tick()'s own poll loop (below) is the place
            // for ongoing handling once the session is running.
            continue;
        }

        if (result == XR_EVENT_UNAVAILABLE) {
            // No event pending yet -- give the runtime a moment and retry.
            // Win32 Sleep(16) replaced with the portable equivalent (was
            // unconditional, undeclared identifier on Android where
            // <windows.h> isn't pulled in transitively via the D3D12
            // branch of vr_xr_bootstrap.hpp).
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            continue;
        }

        // Any other XrResult from xrPollEvent is itself a hard failure.
        return false;
    }
    return false;  // gave up after kMaxAttempts without reaching READY
}
}  // namespace

void initSession(Session* session) {
    g_session = session;
    g_sessionRunning = true;
    g_duskVRSessionActive = true;
    // TODO: call once, after an aurora::gfx device exists:
    // g_handDrawState.typeId = aurora::gfx::register_draw_type(vr_render::handDrawDescriptor());
}

bool isActive() {
    return g_session != nullptr;
}

bool isRenderingToHeadset() {
    return g_renderedToHeadsetThisFrame;
}

bool isVrScreenMode() {
    return isRenderingToHeadset() && dusk::getSettings().game.vrScreenMode.getValue();
}

bool isImmersiveVr() {
    return isRenderingToHeadset() && !isVrScreenMode();
}

bool isEyePassOpen() {
    return g_duskVREyePassOpen;
}

static bool g_vrShadowsActive = false;
static bool g_vrShadowRegistrationLocked = false;

bool areVrShadowsActive() {
    return g_vrShadowsActive;
}

bool isVrShadowRegistrationLocked() {
    return g_vrShadowRegistrationLocked;
}

bool isProtectedVrPassOpen() {
    return g_duskVREyePassOpen || g_duskVRScreenModePassOpen;
}

void getEyeSymmetricFov(float* fovyDeg, float* aspect) {
    vr_render::getEyeSymmetricFov(fovyDeg, aspect);
}

void drawHudBillboard(TGXTexObj* hudTex) {
    // "HUD on Left Arm": watch-style panel on the back of the tracked left
    // hand, shown only while looked at; falls back to the normal
    // head-locked panel if hand tracking isn't valid this frame.
    // Ordinary gameplay only. These use the normal head-locked panel so they
    // stay readable:
    //  - no Link actor: title and file select screens
    //  - menu window open (dMw_c window status != 0): item wheel (2),
    //    collection/pause (3), maps (4/5), save, Agitha, etc.
    //  - pause flag: set by the dMw_c menu capture, kept as a backstop
    //  - any running event: dialogue text boxes, cutscenes, doors
    //  - third person (the hands aren't tracked there)
    auto* hudLink = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
    if (dusk::getSettings().game.vrHudOnLeftArm.getValue() &&
        hudLink != nullptr && dusk::vr::isVrFirstPerson(hudLink) && dMeter2Info_getWindowStatus() == 0 &&
        !dComIfGp_isPauseFlag() && !dComIfGp_event_runCheck()) {
        cXyz hand, backNormal;
        if (vr_link::getTrackedHandWorldPos(true, hand.x, hand.y, hand.z) &&
            vr_link::getLeftBackOfHandWorldNormal(backNormal.x, backNormal.y, backNormal.z)) {
            vr_render::drawHudBillboard(hudTex, &hand, &backNormal);
            return;
        }
    }
    vr_render::drawHudBillboard(hudTex);
}

// Forward declaration -- real definition (and the null-space identity
// fallback it provides) is further down in this file; needed here so
// applyTrackedHandMtx() below can call it for late-latching.
static XrPosef locateSpace(XrSpace space, XrSpace base, XrTime time,
                            XrSpaceLocationFlags* outFlags = nullptr);

// LATE-LATCHING: re-locates the HMD + both controller grip spaces again
// right before writing the tracked-hand joints, on the theory that a
// slightly later real-time sample lets the runtime's xrLocateSpace
// extrapolation use fresher IMU data (standard technique other VR engines
// use to shave sample-to-display latency for hand-tracked geometry).
// Confirmed real but NOT the actual fix for hand lag -- this whole call
// site (reached only via daAlink_c::draw()'s legacy once-per-sim-tick
// path) turned out to never run during a real VR eye pass at all; the
// actual fix is refreshTrackedHandDrawMtxLive() below, called once per real
// frame directly from tick(). Left in place -- harmless (cheap XR calls),
// and still correctly keeps mpLinkHandModel's AnmMtx in sync for whatever
// legacy/flatscreen-adjacent code reads it via that dead path.
void applyTrackedHandMtx(J3DModel* handModel) {
    if (g_session) {
        const XrTime time = g_session->predictedDisplayTime();
        const XrSpace base = g_session->localSpace();
        const XrPosef hmdPose = locateSpace(g_viewSpace, base, time);
        const XrPosef rightPose = locateSpace(g_rightGripSpace, base, time);
        const XrPosef leftPose = locateSpace(g_leftGripSpace, base, time);

        view_class* view = dComIfGd_getView();
        if (view) {
            const cXyz eyeAnchor = vr_link::getVrCameraEyeAnchor(view->lookat.eye);
            vr_link::computeTrackedHandMatrices(hmdPose.position, rightPose, leftPose,
                                                 eyeAnchor, getSmoothTurnYawRad());
        }
    }
    vr_link::applyTrackedHandMtx(handModel);
}

void refreshTrackedHandDrawMtxLive(J3DModel* handModel) {
    vr_link::refreshTrackedHandDrawMtxLive(handModel);
}

void applyTrackedItemMtx(J3DModel* swordModel, J3DModel* shieldModel,
                          float (*leftItemJointMtx)[4], float (*leftHandJointMtx)[4],
                          float (*rightItemJointMtx)[4], float (*rightHandJointMtx)[4]) {
    vr_link::applyTrackedItemMtx(swordModel, shieldModel,
                                  leftItemJointMtx, leftHandJointMtx,
                                  rightItemJointMtx, rightHandJointMtx);
}

void noteTrackedHandMidpoint(bool valid, float x, float y, float z) {
    vr_link::noteTrackedHandMidpoint(valid, cXyz(x, y, z));
}

void refreshTrackedItemMtxLive() {
    vr_link::refreshTrackedItemMtxLive();
}

bool isVrFirstPerson(daAlink_c* link) {
    return vr_link::isFirstPerson(link);
}

void restoreGameBodyPose(daAlink_c* link) {
    vr_link::restoreGameBodyPose(link);
}

bool areVrHandsTracked(daAlink_c* link) {
    return vr_link::isFirstPerson(link) && !vr_link::isHandTrackingSuspended(link);
}

bool isWolfFirstPersonView(daAlink_c* link) {
    return vr_link::isWolfFirstPersonView(link);
}

bool isMidnaOffWolfBack(daMidna_c* midna) {
    return vr_link::isMidnaOffWolfBack(midna);
}

bool shouldTrackHookshotToHand(daAlink_c* link) {
    return vr_link::shouldTrackHookshotToHand(link);
}

void refreshTrackedHeldItemMtxLive() {
    vr_link::refreshTrackedHeldItemMtxLive();
}

bool getTrackedHandWorldPos(bool isLeftHand, float& outX, float& outY, float& outZ) {
    return vr_link::getTrackedHandWorldPos(isLeftHand, outX, outY, outZ);
}

void refreshTrackedItemJointMtxLive() {
    vr_link::refreshTrackedItemJointMtxLive();
}

bool getTrackedItemJointMtx(bool isLeft, float (*outMtx)[4]) {
    return vr_link::getTrackedItemJointMtx(isLeft, outMtx);
}

bool getTrackedHandJointMtx(bool isLeft, float (*outMtx)[4]) {
    return vr_link::getTrackedHandJointMtx(isLeft, outMtx);
}

void refreshTrackedBoomerangMtxLive() {
    vr_link::refreshTrackedBoomerangMtxLive();
}

void refreshTrackedFishingRodMtxLive() {
    vr_link::refreshTrackedFishingRodMtxLive();
}

bool isFishingHookInWater() {
    return vr_link::isFishingHookInWater();
}

bool isFishingRodActive() {
    return vr_link::isFishingRodActive();
}

// "Manual Reeling" (game.vrManualReel): reel speed from the right hand's
// crank gesture this frame (0 = not cranking). Set in tick().
float g_manualReelSpeed = 0.0f;

float getManualReelSpeed() {
    return isImmersiveVr() ? g_manualReelSpeed : 0.0f;
}

bool isRealCutsceneRunning() {
    return vr_link::isRealCutsceneRunning();
}

void refreshTrackedHookshotMtxLive() {
    vr_link::refreshTrackedHookshotMtxLive();
}

void applyVrBodyPositionOffset(J3DModel* bodyModel) {
    vr_link::applyVrBodyPositionOffset(bodyModel);
}

bool isVrForcingBodyYawToHeadset(daAlink_c* link) {
    return vr_link::isVrForcingBodyYawToHeadset(link);
}

void applyVrBodyYawOffset(J3DModel* bodyModel, s16 freshHeadYawS) {
    vr_link::applyVrBodyYawOffset(bodyModel, freshHeadYawS);
}

void refreshVrBodyOffsetsLive(s16 freshHeadYawS) {
    vr_link::refreshVrBodyOffsetsLive(freshHeadYawS);
}

float getSmoothTurnYawRad() {
    return dusk::vr::g_smoothTurnYawRad;
}

s16 getHeadMoveAngleS() {
    return g_headMoveAngleS;
}

bool getIronBootsHeadForward(float* outX, float* outY, float* outZ) {
    if (!dusk::vr::g_playSpaceTiltActive) {
        return false;
    }
    *outX = g_headWorldForward.x;
    *outY = g_headWorldForward.y;
    *outZ = g_headWorldForward.z;
    return true;
}

// Backing state for getVrLightingCamera() (vr_main.hpp). Updated once per
// real frame in tick(), right after the camera eye anchor is computed.
// kVrLightYawTimeConstantSec: how long the fill light takes to follow a new
// head direction (~63% of the way after this long). Longer = calmer.
static constexpr float kVrLightYawTimeConstantSec = 1.0f;
static bool g_vrLightCamValid = false;
static float g_vrLightEye[3] = {0.f, 0.f, 0.f};
static float g_vrLightYawRad = 0.f;

static bool g_vrAudioValid = false;
static Mtx g_vrAudioViewMtx;
// Headset rotation in the frame vr_link::ikAttachHeadToHeadset() takes (see
// vr_render::computeHeadWorldRotation()), set with the audio listener; read
// by dusk_vr_get_player_pose() (end of file).
static Mtx g_vrHeadWorldRot;
static float g_vrAudioEye[3] = {0.f, 0.f, 0.f};
static float g_vrAudioCenter[3] = {0.f, 0.f, 0.f};
static float g_vrListenerPos[3] = {0.f, 0.f, 0.f};

float* getVrListenerPosPtr() {
    return g_vrListenerPos;
}

bool getVrAudioListener(float (*outViewMtx)[4], float outEye[3], float outCenter[3]) {
    if (!g_vrAudioValid || !isImmersiveVr()) {
        return false;
    }
    std::memcpy(outViewMtx, g_vrAudioViewMtx, sizeof(Mtx));
    for (int i = 0; i < 3; ++i) {
        outEye[i] = g_vrAudioEye[i];
        outCenter[i] = g_vrAudioCenter[i];
    }
    return true;
}

bool getVrViewEye(float outEye[3]) {
    if (!g_vrLightCamValid || !isImmersiveVr()) {
        return false;
    }
    for (int i = 0; i < 3; ++i) {
        outEye[i] = g_vrLightEye[i];
    }
    return true;
}

bool getVrLightingCamera(float outEye[3], float outCenter[3]) {
    if (!g_vrLightCamValid || !isImmersiveVr() ||
        getSettings().game.vrLightingMode.getValue() == VrLightingMode::Original) {
        return false;
    }
    // Same yaw convention as current.angle.y / mMoveAngle: 0 faces +Z,
    // positive turns toward +X. 1000 units is arbitrary -- callers only
    // use the eye->centre direction.
    for (int i = 0; i < 3; ++i) {
        outEye[i] = g_vrLightEye[i];
    }
    outCenter[0] = g_vrLightEye[0] + 1000.f * std::sin(g_vrLightYawRad);
    outCenter[1] = g_vrLightEye[1];
    outCenter[2] = g_vrLightEye[2] + 1000.f * std::cos(g_vrLightYawRad);
    return true;
}

// Physical sword (game.vrPhysicalSword): true while the sword hand is moving
// fast enough to count as a swing. Updated once per real frame in tick();
// read once per sim tick by daAlink_c::setAtCollision() to arm the sword's
// real attack hitbox.
static bool g_physicalSwordSwingActive = false;

bool isPhysicalSwordSwingActive() {
    return g_physicalSwordSwingActive;
}

bool getTrackedSwordMtx(float (*outMtx)[4]) {
    return vr_link::getTrackedSwordMtx(outMtx);
}

bool isPhysicalBowMode(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalBowMode(link);
}

bool isPhysicalBowDrawn() {
    return vr_link::isPhysicalBowDrawn();
}

bool getPhysicalBowArrowMtx(unsigned int arrowId, float (*outMtx)[4]) {
    return isImmersiveVr() && vr_link::getPhysicalBowArrowMtx(arrowId, outMtx);
}

bool isPhysicalBowNocked() {
    return isImmersiveVr() && vr_link::isPhysicalBowNocked();
}

bool consumePhysicalBowDrawSound() {
    return isImmersiveVr() && vr_link::consumePhysicalBowDrawSound();
}

bool isLeftHandedBow(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isLeftHandedBow(link);
}

bool getPhysicalBowAimAngles(s16* outYawS, s16* outPitchS) {
    return isImmersiveVr() && vr_link::getPhysicalBowAimAngles(outYawS, outPitchS);
}

float getPhysicalBowStringFrame(float frameMax) {
    return vr_link::getPhysicalBowStringFrame(frameMax);
}

bool isPhysicalSlingshotMode(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalSlingshotMode(link);
}

bool isPhysicalBoomerangMode(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalBoomerangMode(link);
}

bool consumePhysicalBoomerangThrow() {
    return isImmersiveVr() && vr_link::consumePhysicalBoomerangThrow();
}

bool isPhysicalCopyRodMode(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalCopyRodMode(link);
}

bool isPhysicalCopyRodRightHand(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalCopyRodRightHand(link);
}

bool consumePhysicalCopyRodSwing() {
    return isImmersiveVr() && vr_link::consumePhysicalCopyRodSwing();
}

void setPhysicalCopyRodThrowPending() {
    vr_link::setPhysicalCopyRodThrowPending();
}

bool consumePhysicalCopyRodThrowPending() {
    return isImmersiveVr() && vr_link::consumePhysicalCopyRodThrowPending();
}

bool getPhysicalCopyRodTipPos(daAlink_c* link, float& outX, float& outY, float& outZ) {
    cXyz pos;
    if (!isImmersiveVr() || !vr_link::isPhysicalCopyRodMode(link) || !vr_link::getPhysicalCopyRodTipPos(pos)) {
        return false;
    }
    outX = pos.x;
    outY = pos.y;
    outZ = pos.z;
    return true;
}

bool isArrowShotFromTrackedHand(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isFirstPerson(link) && !vr_link::isHandTrackingSuspended(link);
}

bool getPhysicalCopyRodThrowAngles(daAlink_c* link, s16* outPitchS, s16* outYawS) {
    if (!isImmersiveVr() || !vr_link::isPhysicalCopyRodMode(link)) return false;
    getControllerAimAnglesForHand(link->getVrAimHandLeft(), outYawS, outPitchS);
    return true;
}

bool isPhysicalBottleMode(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalBottleMode(link);
}

bool isPhysicalBottleAllowed(daAlink_c* link) {
    return isImmersiveVr() && vr_link::isPhysicalBottleAllowed(link);
}

void setPhysicalBottleButtonHeld(bool held) {
    if (isImmersiveVr()) vr_link::setPhysicalBottleButtonHeld(held);
}

bool consumePhysicalBottleCorkPop() {
    return isImmersiveVr() && vr_link::consumePhysicalBottleCorkPop();
}

int consumePhysicalBottleUse() {
    return isImmersiveVr() ? static_cast<int>(vr_link::consumePhysicalBottleUse()) : 0;
}

bool isPhysicalBottleAtMouth() {
    return isImmersiveVr() && vr_link::isPhysicalBottleAtMouth();
}

bool isPhysicalBottleTipped() {
    return isImmersiveVr() && vr_link::isPhysicalBottleTipped();
}

bool consumePhysicalBottleSwing() {
    return isImmersiveVr() && vr_link::consumePhysicalBottleSwing();
}

bool getPhysicalBottleMtx(float (*outMtx)[4]) {
    return isImmersiveVr() && vr_link::getPhysicalBottleMtx(outMtx);
}

int consumePhysicalSheathRequest() {
    return isImmersiveVr() ? static_cast<int>(vr_link::consumePhysicalSheathRequest()) : 0;
}

unsigned int consumePhysicalGrabStart() {
    return isImmersiveVr() ? vr_link::consumePhysicalGrabStart() : fpcM_ERROR_PROCESS_ID_e;
}

bool getPhysicalGrabPose(unsigned int actorId, float (*outMtx)[4]) {
    return isImmersiveVr() && vr_link::getPhysicalGrabPose(actorId, outMtx);
}

void notePhysicalGrabPulledBomb(unsigned int actorId, int selectItemSlot) {
    if (!isImmersiveVr()) return;
    // The hand whose controller has that item button. Both are on the right
    // controller in tick()'s pad mapping (slot 0 = X = right grip, slot 1 =
    // Y = right trigger; the X/Y buttons on Steam Frame); update this if the
    // mapping ever moves one.
    (void)selectItemSlot;
    vr_link::notePhysicalGrabPulledBomb(actorId, 1);
}

bool consumePhysicalGrabRelease(unsigned int* actorId, float* vel, float (*outPose)[4]) {
    cXyz v;
    if (!vr_link::consumePhysicalGrabRelease(actorId, &v, outPose)) return false;
    vel[0] = v.x;
    vel[1] = v.y;
    vel[2] = v.z;
    return true;
}

bool retargetBoomerangMtxToRightHand(daAlink_c* link, float (*mtx)[4], bool flipModelFlat) {
    return isImmersiveVr() && vr_link::retargetBoomerangMtxToRightHand(link, mtx, flipModelFlat);
}

bool getPhysicalClimbInput(daAlink_c* link, float* outStick, s16* outAngle) {
    return isImmersiveVr() && vr_link::getPhysicalClimbInput(link, outStick, outAngle);
}

bool getPhysicalSwimInput(daAlink_c* link, bool vertical, float* outStick, s16* outYaw, s16* outPitch) {
    return isImmersiveVr() && vr_link::getPhysicalSwimInput(link, vertical, outStick, outYaw, outPitch);
}

bool consumePhysicalSwimStroke() {
    return isImmersiveVr() && vr_link::consumePhysicalSwimStroke();
}

bool isPhysicalSlingshotNocked() {
    return isImmersiveVr() && vr_link::isPhysicalSlingshotNocked();
}

bool consumePhysicalSlingshotDrawSound() {
    return isImmersiveVr() && vr_link::consumePhysicalSlingshotDrawSound();
}

bool isPhysicalSlingshotDrawn() {
    return vr_link::isPhysicalSlingshotDrawn();
}

bool getPhysicalSlingshotShotPos(float& outX, float& outY, float& outZ) {
    cXyz pos;
    if (!isImmersiveVr() || !vr_link::getPhysicalSlingshotShotPos(pos)) return false;
    outX = pos.x;
    outY = pos.y;
    outZ = pos.z;
    return true;
}

float getPhysicalSlingshotBandFrame(float frameMax) {
    return vr_link::getPhysicalSlingshotBandFrame(frameMax);
}


void getControllerAimAngles(s16* outYawS, s16* outPitchS) {
    *outYawS = g_controllerAimYawS;
    *outPitchS = g_controllerAimPitchS;
}

void getControllerAimAnglesForHand(bool leftHand, s16* outYawS, s16* outPitchS) {
    *outYawS = leftHand ? g_controllerAimLeftYawS : g_controllerAimYawS;
    *outPitchS = leftHand ? g_controllerAimLeftPitchS : g_controllerAimPitchS;
}

// Where the world-space aim dot goes this frame, or false for no dot.
// Normally the game's own aim point (mSight, while aiming). Physical Dominion
// Rod: also while the rod is just held with the orb on it, since a swing
// throws from there; the game has no aim point then (Link's body only turns
// to the aim while aiming), so the dot sits along the aiming controller at
// the orb's range -- the same line the orb launches along
// (getPhysicalCopyRodThrowAngles()).
static bool getVrAimDotPos(daAlink_c* link, cXyz& out) {
    if (dusk::getSettings().game.vrHideAimCrosshair.getValue()) return false;
    if (link->getAimSightVisible()) {
        out = vr_link::getLiveAimSightPos(link);
        return true;
    }
    if (!vr_link::isPhysicalCopyRodMode(link) || !vr_link::detail::s_handMtxValid ||
        vr_link::isHandTrackingSuspended(link) || dComIfGp_event_runCheck()) {
        return false;
    }
    if (link->getCopyRodActor() != nullptr || link->mItemAcKeep.getActor() == nullptr ||
        link->checkCopyRodThrowAnime() || !link->checkCopyRodTopUse()) {
        return false;
    }
    const bool left = link->getVrAimHandLeft();
    MtxP hand = left ? vr_link::detail::s_leftHandMtx : vr_link::detail::s_rightHandMtx;
    s16 yawS, pitchS;
    getControllerAimAnglesForHand(left, &yawS, &pitchS);
    const f32 cosPitch = cM_scos(pitchS);
    const cXyz dir(cosPitch * cM_ssin(yawS), -cM_ssin(pitchS), cosPitch * cM_scos(yawS));
    const cXyz start(hand[0][3], hand[1][3], hand[2][3]);
    out = start + dir * link->getCopyRodBallDisMax();
    return true;
}

bool beginMirrorShowsHiddenModels() {
    if (!isImmersiveVr()) {
        return false;
    }
    return vr_link::beginVrHiddenModelsShown();
}

void endMirrorShowsHiddenModels() {
    vr_link::endVrHiddenModelsShown();
}

int getMirrorStereoProjection(float outProj[2][6], float outEyeT[2][3][4]) {
    if (!isImmersiveVr()) {
        return 0;
    }
    if (vr_render::g_activeStereoSetupValid) {
        for (int eye = 0; eye < 2; ++eye) {
            for (int i = 0; i < 6; ++i) {
                outProj[eye][i] = vr_render::g_activeStereoSetup.projVec[eye][i];
            }
            MTXCopy(vr_render::g_activeStereoSetup.eyeT[eye], outEyeT[eye]);
        }
        return 2;
    }
    // Two-pass: view->projMtx is this eye's own projection.
    view_class* view = dComIfGd_getView();
    if (view == nullptr) {
        return 0;
    }
    outProj[0][0] = view->projMtx[0][0];
    outProj[0][1] = view->projMtx[0][2];
    outProj[0][2] = view->projMtx[1][1];
    outProj[0][3] = view->projMtx[1][2];
    outProj[0][4] = view->projMtx[2][2];
    outProj[0][5] = view->projMtx[2][3];
    MTXIdentity(outEyeT[0]);
    return 1;
}

// Seconds left in the "head-driven aim is active" window; set by
// noteHeadDrivenAim() (sim-tick rate) and counted down in tick(). Longer
// than a sim tick so it never drops out between ticks.
static float g_headDrivenAimRemainingSec = 0.f;
static constexpr float kHeadDrivenAimHoldSec = 0.15f;

void noteHeadDrivenAim() {
    g_headDrivenAimRemainingSec = kHeadDrivenAimHoldSec;
}

bool isHeadDrivenAimActive() {
    return g_headDrivenAimRemainingSec > 0.f;
}

void getHeadAimAngles(s16* outYawS, s16* outPitchS) {
    *outYawS = g_headMoveAngleS;
    *outPitchS = g_headAimPitchS;
}

// Call once at startup, after an aurora::gfx device exists (per the
// existing TODO in initSession() -- same timing requirement applies here).
// Returns false on any XR/D3D12 setup failure; caller should proceed
// without VR rather than crash. NOT YET CALLED from anywhere -- still
// needs a call site in m_Do_main.cpp's init path.
bool startup() {
    // TEMP DIAGNOSTIC (v8, remove once confirmed working): confirms startup()
    // is actually being called from m_Do_main.cpp at all -- I've only seen the
    // v7 handoff's description of that call site, never the file itself, so
    // this closes that gap rather than assuming it's wired correctly.
    duskVrLog("[dusk::vr::startup] called\n");
    // Declared here, outside the try block, so the catch block below can
    // still reference it (with an empty systemName, from the aggregate
    // init's zero-fill) even if the exception happened before
    // xrGetSystemProperties() ever ran -- e.g. vr_xr::initialize() itself
    // throwing. Queried once inside the try block below (cheap -- a single
    // OpenXR call, not per-frame) so every later log line in this function
    // can say which runtime it's talking about. Genuinely useful for real
    // user bug reports: most of this project's VR history (see
    // vr-mod-notes section 6, stereo eye alignment, aim-pose calibration,
    // etc.) turned out to be runtime-specific (SteamVR vs. Virtual Desktop
    // vs. Meta Link), and today none of that is visible outside a
    // debugger session.
    XrSystemProperties sysProps{XR_TYPE_SYSTEM_PROPERTIES};
    try {
        vr_xr::Bootstrap boot = vr_xr::initialize();
#if DUSK_VR_XR_GRAPHICS_VULKAN
        // XR_FB_space_warp: the runtime's recommended motion-vector image
        // size rides on the system properties query (chained struct).
        XrSystemSpaceWarpPropertiesFB spaceWarpProps{XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB};
        if (boot.hasSpaceWarp) {
            sysProps.next = &spaceWarpProps;
        }
#endif
        xrGetSystemProperties(boot.instance, boot.systemId, &sysProps);

        vr_xr::XrGraphicsDevice gfx;
        // Real fix for the CPU-readback round trip this file's own
        // [dusk::vr::perf] instrumentation measured (see Session::
        // sameDeviceAsAurora_'s comment in vr_xr_submit.hpp for the full
        // "why" -- the short version: createXrGraphicsDevice() below always
        // mints a SECOND, separate ID3D12Device for the XR session, which
        // is exactly why every eye used to need a blocking CPU round trip
        // to reach the swapchain image at all). If the XR runtime's
        // required adapter is the SAME one Aurora's own Dawn device already
        // landed on (the common case -- most VR rigs are single-dGPU),
        // reuse THAT device/queue for the XR session instead --
        // SharedTextureMemoryD3D12ResourceDescriptor then works exactly as
        // Dawn's own header documents it (same-device resource import, no
        // cross-device shared handle/fence needed), and each eye becomes a
        // single GPU-side copy instead of a blocking MapAsync + manual
        // cross-device upload. Falls back to the old separate-device path
        // (unchanged, still fully correct) whenever the adapters don't
        // match or can't be verified -- see adapterMatchesXrRequirement()'s
        // own comment for why "can't verify" defaults to false/fallback
        // rather than assuming a match.
        bool reusedAuroraDevice = false;
#if !DUSK_VR_XR_GRAPHICS_VULKAN
        LUID actualAuroraLuid{};
        const bool adaptersMatch = dusk::vr::adapterMatchesXrRequirement(
            aurora::webgpu::g_adapterInfo, boot.d3d12Requirements.adapterLuid, &actualAuroraLuid);
        // ALSO requires aurora::webgpu::g_sharedTextureMemoryD3D12Supported
        // -- confirmed 2026-09-16 in-headset (real crash, AMD RX 5700 XT):
        // Dawn's ImportSharedTextureMemory() throws a FATAL uncaptured
        // error ("FeatureName::SharedTextureMemoryD3D12Resource is not
        // enabled") if that feature wasn't requested at device-creation
        // time -- it cannot be enabled retroactively. gpu.cpp already
        // requests it IF g_adapter.HasFeature(...) says the adapter
        // actually supports it (same pattern as the already-existing
        // g_sharedFenceDxgiSupported check for VR fence sync) -- but on
        // this adapter/driver it apparently doesn't, so the feature was
        // never requested and calling ImportSharedTextureMemory() crashed
        // the whole game the first time ensureSwapchainTexture() ran.
        // Checking the flag here, BEFORE ever reaching that call, is the
        // correct fix -- same-adapter alone isn't sufficient, the specific
        // Dawn feature has to actually be enabled too.
        if (adaptersMatch && aurora::webgpu::g_sharedTextureMemoryD3D12Supported) {
            dusk::vr::getD3D12DeviceAndQueue(aurora::webgpu::g_device, gfx.device, gfx.commandQueue);
            reusedAuroraDevice = true;
            duskVrLog("[dusk::vr::startup] XR-required adapter matches Aurora's own AND "
                      "SharedTextureMemoryD3D12Resource is supported -- reusing Aurora's "
                      "D3D12 device for the XR session (GPU-direct swapchain copy, no CPU "
                      "readback)\n");
        } else {
            gfx = vr_xr::createXrGraphicsDevice(boot);
            char msg[256];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] not using the GPU-direct swapchain path "
                        "(adaptersMatch=%d, sharedTextureMemorySupported=%d) -- creating a "
                        "separate XR-side D3D12 device, falling back to the CPU-readback "
                        "copy path\n",
                        adaptersMatch, aurora::webgpu::g_sharedTextureMemoryD3D12Supported);
            duskVrLog(msg);
        }
#else
        gfx = vr_xr::createXrGraphicsDevice(boot);
#endif

        XrSpace localSpace = XR_NULL_HANDLE;
        XrSpace viewSpace = XR_NULL_HANDLE;
        XrSession session = vr_xr::createXrSession(boot, gfx, &localSpace, &viewSpace);
        // FIXED this session: g_viewSpace used to stay XR_NULL_HANDLE for the
        // whole session (nothing ever assigned it) -- see createXrSession's
        // updated comment. Real head tracking now flows into hmdPose in
        // tick() below.
        g_viewSpace = viewSpace;

#if DUSK_VR_XR_GRAPHICS_VULKAN
        // Quest performance hints (2026-09-20, perf item #3 -- see
        // vr-mod-notes). Both extensions are optional and only reach here
        // if vr_xr::initialize() found the runtime advertises them.
        //
        // 1. XR_EXT_performance_settings: request SUSTAINED_HIGH for both
        //    CPU and GPU. The runtime's default level is lower; the
        //    intermittent frame dips on Quest 3 are partly clock-related.
        //    BOOST exists too but is documented as short-term only (the
        //    runtime backs off from it on its own) -- SUSTAINED_HIGH is the
        //    standard "this is a demanding app" request. (The 2026-09-20
        //    GPU BOOST experiment bought nothing measurable; both domains
        //    are back on SUSTAINED_HIGH.) Gated by game.vrHighClocks.
        if (!dusk::getSettings().game.vrHighClocks.getValue()) {
            duskVrLog("[dusk::vr::startup] High Clocks off -- runtime default clocks\n");
        } else if (boot.hasPerformanceSettings && boot.xrPerfSettingsSetPerformanceLevelEXT_) {
            const XrResult cpuRes = boot.xrPerfSettingsSetPerformanceLevelEXT_(
                session, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
            const XrResult gpuRes = boot.xrPerfSettingsSetPerformanceLevelEXT_(
                session, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
            char msg[192];
            std::snprintf(msg, sizeof(msg),
                          "[dusk::vr::startup] XR_EXT_performance_settings: SUSTAINED_HIGH cpu=%d gpu=%d\n",
                          static_cast<int>(cpuRes), static_cast<int>(gpuRes));
            duskVrLog(msg);
        } else {
            duskVrLog("[dusk::vr::startup] XR_EXT_performance_settings not available -- runtime default clocks\n");
        }

        // 2. XR_KHR_android_thread_settings: tell the runtime which of our
        //    threads are the hot ones so it keeps them on the big cores.
        //    This thread (the one running startup()/tick(), i.e. the game's
        //    main loop calling xrWaitFrame/xrBeginFrame/xrEndFrame) is
        //    APPLICATION_MAIN; aurora's render worker (the thread that
        //    actually submits to the Vulkan queue) is RENDERER_MAIN; the GX
        //    FIFO processor (records the GX stream into Dawn commands that
        //    feed the render worker) is RENDERER_WORKER. Thread ids come
        //    from aurora::thread::native_thread_id_for(), a small registry
        //    added to aurora's Thread wrapper for exactly this -- 0 means
        //    that thread hasn't been started (e.g. FIFO processing not in
        //    threaded mode), in which case it's just skipped.
#if DUSK_VR_PLATFORM_ANDROID
        if (boot.hasAndroidThreadSettings && boot.xrSetAndroidApplicationThreadKHR_) {
            const uint32_t mainTid = static_cast<uint32_t>(gettid());
            const uint32_t renderTid =
                static_cast<uint32_t>(aurora::thread::native_thread_id_for("Aurora render worker"));
            const uint32_t fifoTid =
                static_cast<uint32_t>(aurora::thread::native_thread_id_for("Aurora FIFO processor"));
            const XrResult mainRes = boot.xrSetAndroidApplicationThreadKHR_(
                session, XR_ANDROID_THREAD_TYPE_APPLICATION_MAIN_KHR, mainTid);
            const XrResult renderRes = renderTid != 0
                ? boot.xrSetAndroidApplicationThreadKHR_(
                      session, XR_ANDROID_THREAD_TYPE_RENDERER_MAIN_KHR, renderTid)
                : XR_ERROR_VALIDATION_FAILURE;
            const XrResult fifoRes = fifoTid != 0
                ? boot.xrSetAndroidApplicationThreadKHR_(
                      session, XR_ANDROID_THREAD_TYPE_RENDERER_WORKER_KHR, fifoTid)
                : XR_ERROR_VALIDATION_FAILURE;
            char msg[256];
            std::snprintf(msg, sizeof(msg),
                          "[dusk::vr::startup] XR_KHR_android_thread_settings: main tid=%u res=%d, "
                          "render worker tid=%u res=%d, fifo tid=%u res=%d\n",
                          mainTid, static_cast<int>(mainRes), renderTid, static_cast<int>(renderRes),
                          fifoTid, static_cast<int>(fifoRes));
            duskVrLog(msg);
        } else {
            duskVrLog("[dusk::vr::startup] XR_KHR_android_thread_settings not available\n");
        }
#endif  // DUSK_VR_PLATFORM_ANDROID
#endif

#if DUSK_VR_XR_GRAPHICS_VULKAN
        // 3. XR_FB_display_refresh_rate: tick() requests
        //    game.vrDisplayRefreshRate once the session is running and
        //    again whenever the setting changes. Also XR_FB_composition_layer_
        //    settings (Super Resolution). Both only exist on the Vulkan
        //    Bootstrap (and are only enabled on standalone).
        g_hasLayerSettings = boot.hasLayerSettings;
        if (boot.hasDisplayRefreshRate) {
            g_enumerateDisplayRefreshRates = boot.xrEnumerateDisplayRefreshRatesFB_;
            g_requestDisplayRefreshRate = boot.xrRequestDisplayRefreshRateFB_;
            g_appliedDisplayRefreshRateSetting = -1;
        }
#endif

        // FIXED this session: g_rightGripSpace/g_leftGripSpace had the exact
        // same problem as g_viewSpace did before it (see above) -- nothing
        // ever created an action set, let alone attached it or created
        // action spaces from it, so both stayed XR_NULL_HANDLE and
        // vr_link::buildHandMtx() rendered hands at tracking-space origin
        // (see the TODO that used to sit above their declaration).
        vr_xr::HandActions handActions =
            vr_xr::createHandActionSet(boot.instance, boot.hasFrameController);
        duskVrLog(boot.hasFrameController
                      ? "[dusk::vr::startup] Steam Frame controller profile enabled\n"
                      : "[dusk::vr::startup] Steam Frame controller profile not offered by runtime\n");
        vr_xr::attachAndCreateHandSpaces(session, handActions, &g_leftGripSpace, &g_rightGripSpace,
                                          &g_leftAimSpace, &g_rightAimSpace);
        g_handActionSet = handActions.actionSet;

        // NEW (gameplay controller input): the new button/axis actions live
        // in the same action set attached above, so no separate attach call
        // is needed -- just carry the handles forward for tick() to query.
        g_triggerValueAction = handActions.triggerValueAction;
        g_squeezeValueAction = handActions.squeezeValueAction;
        g_thumbstickAction = handActions.thumbstickAction;
        g_primaryClickAction = handActions.primaryClickAction;
        g_secondaryClickAction = handActions.secondaryClickAction;
        g_menuClickAction = handActions.menuClickAction;
        g_stickClickAction = handActions.stickClickAction;
        g_hapticAction = handActions.hapticAction;
        g_leftHandPath = handActions.leftHandPath;
        g_rightHandPath = handActions.rightHandPath;
        g_gamepadActions = handActions.gamepad;
        g_frameProfilePath = handActions.frameProfilePath;

#if DUSK_VR_XR_GRAPHICS_VULKAN
        // Vulkan's Session constructor takes the whole XrGraphicsDevice
        // (needs gfx.physicalDevice + gfx.queueFamilyIndex too, not just
        // device/queue -- see vr_xr_submit.hpp's Session constructor
        // comment) rather than the D3D12 branch's two decomposed ComPtrs.
        g_ownedSession = std::make_unique<Session>(boot.instance, boot.systemId, session, localSpace, gfx);
#else
        g_ownedSession = std::make_unique<Session>(boot.instance, boot.systemId, session, localSpace, gfx.device, gfx.commandQueue);
#endif
        g_ownedSession->setSameDeviceAsAurora(reusedAuroraDevice);
#if DUSK_VR_XR_GRAPHICS_VULKAN
        // Shared-image GPU-direct swapchain-copy path (see Session::
        // ensureSharedImageResources()'s comment) -- requires BOTH sides to
        // independently support opaque-fd memory sharing: Dawn's own
        // adapter (aurora::webgpu::g_vulkanSharedImageExportSupported,
        // requested at Dawn device-creation time in gpu.cpp) and the
        // XR-side device's actually-enabled VK_KHR_external_memory_fd
        // (gfx.supportsExternalMemoryFd, from createXrGraphicsDevice()
        // above). Same "both sides must independently support it, don't
        // assume" shape as the D3D12 path's adaptersMatch+
        // g_sharedTextureMemoryD3D12Supported pair.
        // Opaque-fd sharing only works when Dawn and the XR runtime picked
        // the same GPU (always true on Quest; not guaranteed on a desktop
        // with an iGPU + dGPU).
        const bool sameGpu = aurora::webgpu::g_adapterInfo.vendorID == gfx.vendorID &&
                             aurora::webgpu::g_adapterInfo.deviceID == gfx.deviceID;
        if (!sameGpu) {
            char msg[200];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] Dawn adapter %04x:%04x differs from the XR runtime's GPU "
                        "%04x:%04x -- GPU-direct path disabled\n",
                        aurora::webgpu::g_adapterInfo.vendorID, aurora::webgpu::g_adapterInfo.deviceID,
                        gfx.vendorID, gfx.deviceID);
            duskVrLog(msg);
        }
        const bool sharedImageSupported =
            sameGpu && aurora::webgpu::g_vulkanSharedImageExportSupported && gfx.supportsExternalMemoryFd;
        g_ownedSession->setUsesSharedImageGpuDirect(sharedImageSupported);
        {
            char msg[256];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] shared-image GPU-direct swapchain path: "
                        "dawnSupported=%d xrDeviceSupported=%d -> %s\n",
                        aurora::webgpu::g_vulkanSharedImageExportSupported,
                        gfx.supportsExternalMemoryFd, sharedImageSupported ? "ENABLED" : "disabled (falling back to CPU readback)");
            duskVrLog(msg);
        }
        // Async semaphore-gated handoff for the shared-image path above
        // (see Session::finishSharedImageGpuCopy()'s own comment) -- independent
        // gate from sharedImageSupported itself: even if that path is disabled
        // entirely, this flag is harmless to set (never consulted unless
        // usesSharedImageGpuDirect() is also true).
        g_ownedSession->setSupportsExternalSemaphoreFd(gfx.supportsExternalSemaphoreFd);
        {
            char msg[160];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] shared-image async semaphore handoff: "
                        "xrDeviceSupportsExternalSemaphoreFd=%d\n",
                        gfx.supportsExternalSemaphoreFd);
            duskVrLog(msg);
        }
        // Space warp rides the shared-image hand-off above (its MV/depth
        // images are more ExportedImages on the same submit); swapchains
        // and per-slot resources are created lazily the first frame the
        // game.vrSpaceWarp setting is on.
        g_ownedSession->setSpaceWarpSupport(boot.hasSpaceWarp, spaceWarpProps.recommendedMotionVectorImageRectWidth,
                                            spaceWarpProps.recommendedMotionVectorImageRectHeight);
        {
            char msg[200];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] XR_FB_space_warp: %s (recommended motion-vector image %ux%u per eye)\n",
                        boot.hasSpaceWarp ? "available" : "not advertised by this runtime",
                        spaceWarpProps.recommendedMotionVectorImageRectWidth,
                        spaceWarpProps.recommendedMotionVectorImageRectHeight);
            duskVrLog(msg);
        }
#endif
        // Real "is this SteamVR" signal for Session::effectiveGammaExponent()
        // -- see isSteamVr_'s own comment (vr_xr_submit.hpp) for why this can
        // no longer be inferred from which swapchain format ended up chosen.
        // Substring check, not exact match: sysProps.systemName is a
        // free-form runtime-supplied string ("SteamVR/OpenXR",
        // "SteamVR/OpenXR : oculus", etc. across driver versions), not a
        // stable enum.
        g_ownedSession->setIsSteamVr(std::strstr(sysProps.systemName, "SteamVR") != nullptr);
        // Registers the encoder task type backing encodeEyeCopy()'s Dawn-side
        // copy (see vr_xr_submit.hpp's Session::registerCpuCopyEncoderTask).
        // Must happen before the first endEye()/encodeEyeCopy() call, which
        // this satisfies since tick() can't run until g_session is set below.
        g_ownedSession->registerCpuCopyEncoderTask();
        // NOTE: initSession() (which sets g_session, and therefore isActive())
        // is deliberately NOT called here yet -- see below. It used to be
        // called immediately after construction, which meant isActive() could
        // report true even if the session never actually began (e.g. this
        // session's waitForSessionReadyAndBegin() timing out stuck at IDLE).
        // tick() would then run against a session xrBeginSession was never
        // called on -- an illegal call sequence per the OpenXR spec, and the
        // likely cause of the crash. g_session now only gets set once we've
        // confirmed xrBeginSession() actually succeeded, below.

        // One-swapchain-vs-per-eye decision: ONE double-wide swapchain shared by
        // both eyes (arraySize=1, width = 2x per-eye recommended width), rather
        // than two separate XrSwapchain handles. This matches what tick() already
        // assumed (single g_session->swapchain() handle, imageArrayIndex=0 for
        // both eyes) -- per-eye swapchains would need that call site reworked too.
        // tick()'s per-eye imageRect offset is updated below to match (right eye
        // occupies the second half of the double-wide image).
        std::vector<XrViewConfigurationView> configViews =
            g_ownedSession->enumerateViewConfigurationViews(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO);
        if (configViews.empty()) {
            // TEMP DIAGNOSTIC (v8, remove once startup() is confirmed working
            // in-headset): view configuration enumeration returned no eyes at
            // all -- suggests the runtime/system wasn't ready, not a format or
            // swapchain problem specifically. Visible via DebugView (Sysinternals)
            // or a debugger's Output window; not routed to real DuskLog since
            // that call site still isn't confirmed (see catch block below).
            duskVrLog("[dusk::vr::startup] FAILED: enumerateViewConfigurationViews returned 0 views\n");
            VrLog.error("startup failed: enumerateViewConfigurationViews returned 0 views (runtime: {})",
                        sysProps.systemName);
            return false;
        }
        // Per-eye recommended size is assumed identical across both eyes here
        // (true for every real HMD OpenXR runtime reports today) -- using
        // configViews[0] for both.
        // game.vrRenderScale: per-axis fraction of the recommended size,
        // rounded down to a multiple of 8. Fixed for the session -- it sizes
        // the swapchain here and every per-frame consumer (eye passes,
        // shared images, composition layer rects) reads g_eyeImageWidth/
        // Height instead of the runtime's recommended values.
        {
            const float scale = std::clamp(dusk::getSettings().game.vrRenderScale.getValue(), 0.5f, 1.0f);
            const auto scaled = [scale](uint32_t v) {
                const uint32_t s = static_cast<uint32_t>(static_cast<float>(v) * scale) & ~7u;
                return std::max<uint32_t>(s, 64);
            };
            g_eyeImageWidth = scaled(configViews[0].recommendedImageRectWidth);
            g_eyeImageHeight = scaled(configViews[0].recommendedImageRectHeight);
        }
        const uint32_t eyeWidth = g_eyeImageWidth;
        const uint32_t eyeHeight = g_eyeImageHeight;
        {
            char msg[240];
            duskVrSnprintf(msg, sizeof(msg),
                "[dusk::vr::startup] eye image size: recommended %ux%u, max %ux%u, scale %.2f -> %ux%u "
                "(swapchain %ux%u)\n",
                configViews[0].recommendedImageRectWidth, configViews[0].recommendedImageRectHeight,
                configViews[0].maxImageRectWidth, configViews[0].maxImageRectHeight,
                dusk::getSettings().game.vrRenderScale.getValue(), eyeWidth, eyeHeight, eyeWidth * 2, eyeHeight);
            duskVrLog(msg);
        }

        // Real pixel format, cross-checked against Aurora's actual color target
        // instead of the previously-assumed RGBA8Unorm.
        const int64_t dxgiFormat = toDxgiSwapchainFormat(aurora::gfx::color_format());

        if (!g_ownedSession->createSwapchain(eyeWidth * 2, eyeHeight, dxgiFormat)) {
            // TEMP DIAGNOSTIC (v8, remove once confirmed working): xrCreateSwapchain
            // itself failed (wrong format, wrong size, or runtime rejected it) --
            // distinct from the "0 views" case above and from the catch block's
            // "threw before getting this far" case.
            char msg[256];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] FAILED: createSwapchain(%u, %u, dxgiFormat=%lld) returned false\n",
                        eyeWidth * 2, eyeHeight, static_cast<long long>(dxgiFormat));
            duskVrLog(msg);
            VrLog.error("startup failed: createSwapchain({}, {}, dxgiFormat={}) returned false (runtime: {})",
                        eyeWidth * 2, eyeHeight, dxgiFormat, sysProps.systemName);
            return false;
        }

        // NEW this session -- the actual fix for the hang: xrCreateSession()
        // alone doesn't start a session. Block (boundedly) here until the
        // runtime reports READY and xrBeginSession() succeeds, so that by
        // the time startup() returns true, the session is genuinely running
        // and tick()'s xrWaitFrame() has something to wait on.
        if (!waitForSessionReadyAndBegin(boot.instance, g_ownedSession->session())) {
            duskVrLog(
                "[dusk::vr::startup] FAILED: session never reached READY / "
                "xrBeginSession failed (see session-state log lines above)\n");
            VrLog.error("startup failed: session never reached READY / xrBeginSession failed (runtime: {})",
                        sysProps.systemName);
            return false;
        }

        // Only now -- session confirmed actually begun -- do we let
        // isActive() start reporting true and expose the instance handle
        // tick()'s event pump needs.
        initSession(g_ownedSession.get());
        g_xrInstance = boot.instance;

        // TEMP DIAGNOSTIC (v8, remove once confirmed working): success case,
        // to distinguish "startup() ran and succeeded" from "startup() was
        // never called at all" -- both currently look identical from the
        // outside (grey screen, no failure log). Prints the actual swapchain
        // dimensions/format used so we can also sanity-check those.
        {
            char msg[256];
            duskVrSnprintf(msg, sizeof(msg),
                        "[dusk::vr::startup] SUCCEEDED: swapchain %ux%u dxgiFormat=%lld\n",
                        eyeWidth * 2, eyeHeight, static_cast<long long>(dxgiFormat));
            duskVrLog(msg);
        }
        VrLog.info("startup succeeded: runtime={} swapchain={}x{} dxgiFormat={}",
                   sysProps.systemName, eyeWidth * 2, eyeHeight, dxgiFormat);

        // Phase 1 of the VR-controller-drives-the-Dusklight-menu feature
        // (see vr_menu_gamepad.hpp's own header comment) -- attach once
        // here, now that the session is confirmed up. Not fatal if this
        // fails (logs internally); VR still works without it, just without
        // menu access.
        ensureVrMenuGamepadAttached();

#if DUSK_VR_PLATFORM_ANDROID
        // Standalone Android/Quest: the Activity's own window is never
        // visible while the OpenXR session owns the display, but aurora's
        // render worker still acquired+presented it every frame -- and
        // GetCurrentTexture() on that surface blocked 6-15ms/frame waiting
        // on its buffer queue (measured on a real Quest 3, 2026-09-19),
        // stalling every synchronize() caller behind it. Skip it for the
        // session's lifetime; re-enabled where the session tears down.
        aurora::gfx::set_surface_present_suppressed(true);
        duskVrLog("[dusk::vr::startup] window-surface present suppressed for the VR session (Android)\n");
#endif

        return true;
    } catch (const std::exception& e) {
        // Catches everything upstream, including toDxgiSwapchainFormat()
        // throwing on an aurora::gfx::color_format() value not yet in its
        // switch, or any OpenXR/D3D12 setup call (xrCreateInstance,
        // D3D12CreateDevice, xrCreateSession, etc.) failing via
        // vr_xr::checkResult(). NOW routed to real DuskLog too (closes the
        // old TODO here) -- this is the single most valuable line for a
        // real user's "VR doesn't work" report: previously this whole
        // function silently fell back to flatscreen with zero trace
        // outside a debugger session (see vr-mod-notes section 6's own
        // note on this). sysProps.systemName may be empty here if the
        // throw happened before it was queried (e.g. vr_xr::initialize()
        // itself failing) -- that's fine, an empty runtime name is itself
        // informative (means it failed before even reaching the runtime).
        char msg[512];
        duskVrSnprintf(msg, sizeof(msg), "[dusk::vr::startup] EXCEPTION: %s\n", e.what());
        duskVrLog(msg);
        VrLog.error("startup failed: exception: {} (runtime: {})", e.what(), sysProps.systemName);
        return false;
    }
}

static XrPosef locateSpace(XrSpace space, XrSpace base, XrTime time,
                            XrSpaceLocationFlags* outFlags) {
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (space == XR_NULL_HANDLE) {
        if (outFlags) *outFlags = 0;
        return XrPosef{{0, 0, 0, 1}, {0, 0, 0}};  // identity fallback
    }
    xrLocateSpace(space, base, time, &loc);
    if (outFlags) *outFlags = loc.locationFlags;
    return loc.pose;
}

namespace {
// ROOT-CAUSED 2026-08-08 (section 20 continuation -- the "hands/body lag
// behind" investigation): a real capture caught dusk::frame_interp::
// begin_frame() firing multiple times in rapid succession mid-scene-draw
// (see [dusk::frameinterp::beginframe] in the diagnostic added to that
// function), with a step=0.0 argument landing right in the middle of an
// otherwise-healthy frame -- and tick() unconditionally resets
// g_duskVREyePassOpen = false at its own top on EVERY call. An exhaustive
// codebase-wide search found dusk::frame_interp::begin_frame() has only
// ONE real caller (m_Do_main.cpp's three call sites, all part of one
// straight-line sequence immediately before dusk::vr::tick() is invoked)
// -- there is no code path that legitimately calls it again mid-tick().
// The only way to reproduce the observed pattern is if tick() itself is
// being called RE-ENTRANTLY -- a nested call starting while an outer
// tick() call is still mid-draw, most likely triggered by a nested
// Windows message pump somewhere deep in the scene draw (the corruption
// correlated tightly with water's GXCopyTex/resolve_pass substitution in
// the captures that showed it, though that specific trigger is not
// independently confirmed) -- clobbering the outer call's in-progress
// state (g_duskVREyePassOpen, and indirectly g_step via the nested call's
// own begin_frame-adjacent work) out from under it.
//
// Fix: guard tick() against re-entrancy directly, rather than continuing
// to hunt for the exact nested-pump trigger -- this closes the symptom
// regardless of what causes the nested call, and any real fix for the
// nested-pump cause itself (if one is ever found) can layer on top
// without conflicting with this guard. RAII rather than a plain flag +
// manual reset at every return point: tick() has many early-return paths
// (no session, XR call failures, shouldRender==false, view not ready,
// etc.) and a plain flag would need updating at every single one --
// easy to miss one and leave the guard permanently "stuck" true.
struct TickReentrancyGuard {
    bool& flag;
    bool weAcquired;
    explicit TickReentrancyGuard(bool& f) : flag(f), weAcquired(!f) {
        if (weAcquired) flag = true;
    }
    ~TickReentrancyGuard() {
        if (weAcquired) flag = false;
    }
    bool alreadyRunning() const { return !weAcquired; }
};
}  // namespace

namespace {

#if DUSK_VR_XR_GRAPHICS_VULKAN
// ---------------------------------------------------------------------------
// Space warp (XR_FB_space_warp) -- the game-side half. See Session's SPACE
// WARP section (vr_xr_submit.hpp) for the GPU/XR plumbing; this computes the
// per-eye reprojection constants the motion-vector pass needs and the
// layer-level quantities (near/far in meters, app-space delta pose).
// ---------------------------------------------------------------------------

// Plain 4x4, row-major, column-vector convention (clip = M * v) -- the
// convention aurora's shader applies once the uniform is uploaded
// column-major (see SpaceWarpUniforms).
struct SwMat4 {
    float m[4][4];
};
static SwMat4 swMul(const SwMat4& a, const SwMat4& b) {
    SwMat4 r{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + a.m[i][3] * b.m[3][j];
        }
    }
    return r;
}
static SwMat4 swFromMtx(const Mtx src) {  // 3x4 affine -> 4x4
    SwMat4 r{};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 4; ++j) {
            r.m[i][j] = src[i][j];
        }
    }
    r.m[3][3] = 1.f;
    return r;
}
// The exact clip transform aurora builds from GXSetProjection's six
// parameters for a perspective draw (shader_info.cpp's stereo block), with
// the reversed-Z fixup: rows {p0,0,p1,0}, {0,p2,p3,0}, -{0,0,p4,p5}, {0,0,-1,0}.
static SwMat4 swProjFromParams(const float p[6]) {
    SwMat4 r{};
    r.m[0][0] = p[0];
    r.m[0][2] = p[1];
    r.m[1][1] = p[2];
    r.m[1][2] = p[3];
    r.m[2][2] = -p[4];
    r.m[2][3] = -p[5];
    r.m[3][2] = -1.f;
    return r;
}

// Previous rendered frame, per eye: what this frame's pixels get
// reprojected through. Invalid on the first frame and after a cut.
struct SwEyeHistory {
    bool valid = false;
    SwMat4 view{};   // V_eye (4x4 of the 3x4 eyePoseToViewMtx result)
    float proj[6]{}; // GXSetProjection parameters
};
static SwEyeHistory g_swPrevEye[2];
// The app space's pose in the game world (meters, world axes) last frame,
// for XrCompositionLayerSpaceWarpInfoFB::appSpaceDeltaPose.
static bool g_swPrevPoseValid = false;
static cXyz g_swPrevAnchor;
static float g_swPrevYaw = 0.f;
// Anchor jump (game units) treated as a cut (load, warp, cutscene camera
// change): motion vectors are zeroed for that frame instead of pointing at
// wherever the previous camera was. 5m.
static constexpr float kSwCutDistanceUnits = 500.f;

// Layer-level values tick() computes for submitFrame() to chain.
struct SwLayerExtras {
    XrPosef appSpaceDeltaPose{};
    float nearZ = 0.f;
    float farZ = 0.f;
};

// Builds this frame's SpaceWarpUniforms from the same view/projection
// inputs beginStereoPass() rendered with, pushes the MV pass, and rolls
// the history. Returns false if nothing was encoded this frame.
static bool spaceWarpEncodeFrame(const vr_render::StereoParams& sp, const aurora::gfx::ResolvedTargets& targets,
                                 uint32_t eyeWidth, uint32_t eyeHeight, SwLayerExtras* extras) {
    view_class* view = dComIfGd_getView();
    if (view == nullptr || !targets.depth) {
        static bool s_loggedNoDepth = false;
        if (!s_loggedNoDepth && view != nullptr) {
            s_loggedNoDepth = true;
            duskVrLog("[dusk::vr] space warp: eye pass produced no depth snapshot (unsupported on this device?) "
                      "-- no motion vectors this session\n");
        }
        return false;
    }
    const float nearZ = view->near_;
    const float farZ = view->far_;

    // A cut invalidates the history: the previous frame's camera has no
    // relationship to this one, and reprojecting through it would hand the
    // runtime enormous, wrong vectors for one frame.
    if (g_swPrevPoseValid) {
        const float dx = sp.eyeAnchor.x - g_swPrevAnchor.x;
        const float dy = sp.eyeAnchor.y - g_swPrevAnchor.y;
        const float dz = sp.eyeAnchor.z - g_swPrevAnchor.z;
        if (dx * dx + dy * dy + dz * dz > kSwCutDistanceUnits * kSwCutDistanceUnits) {
            g_swPrevEye[0].valid = g_swPrevEye[1].valid = false;
            g_swPrevPoseValid = false;
        }
    }

    SpaceWarpUniforms u{};
    for (int eye = 0; eye < 2; ++eye) {
        // Exactly beginStereoPass()'s per-eye view and projection.
        Mtx eyeView;
        vr_render::eyePoseToViewMtx(eyeView, sp.eyePose[eye], sp.hmdPose.position, sp.eyeAnchor,
                                    vr_render::kEyePosScale, sp.smoothTurnYawRad);
        Mtx44 eyeProj;
        vr_render::eyeFovToProjMtx(eyeProj, sp.eyeFov[eye], nearZ, farZ);
        const float proj[6] = {eyeProj[0][0], eyeProj[0][2], eyeProj[1][1],
                               eyeProj[1][2], eyeProj[2][2], eyeProj[2][3]};

        Mtx invEyeView;
        MTXInverse(eyeView, invEyeView);
        const SwMat4 curView = swFromMtx(eyeView);
        const SwMat4 invCurView = swFromMtx(invEyeView);

        const SwEyeHistory& prev = g_swPrevEye[eye];
        // No history: reproject through this frame's own transform, i.e.
        // motion vectors come out exactly zero.
        const SwMat4 prevView = prev.valid ? prev.view : curView;
        const SwMat4 prevProj = swProjFromParams(prev.valid ? prev.proj : proj);
        const SwMat4 m = swMul(prevProj, swMul(prevView, invCurView));
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                u.prevFromCurView[eye][col * 4 + row] = m.m[row][col];  // column-major
            }
        }
        u.invProj[eye][0] = proj[0];
        u.invProj[eye][1] = proj[1];
        u.invProj[eye][2] = proj[2];
        u.invProj[eye][3] = proj[3];

        g_swPrevEye[eye].valid = true;
        g_swPrevEye[eye].view = curView;
        std::memcpy(g_swPrevEye[eye].proj, proj, sizeof(proj));
    }
    u.nearFar[0] = nearZ;
    u.nearFar[1] = farZ;
    {
        const auto& g = dusk::getSettings().game;
        uint32_t flags = 0;
        if (g.vrSpaceWarpDebugNegateMv.getValue()) flags |= 1u;
        if (g.vrSpaceWarpDebugFlipMvY.getValue()) flags |= 2u;
        if (g.vrSpaceWarpDebugZeroMv.getValue()) flags |= 4u;
        if (g.vrSpaceWarpDebugFlatDepth.getValue()) flags |= 8u;
        if (g.vrSpaceWarpDebugFlipImage.getValue()) flags |= 16u;
        if (g.vrSpaceWarpDebugReversedDepth.getValue()) flags |= 32u;
        if (g.vrSpaceWarpDebugRawProbe.getValue()) flags |= 64u;
        u.nearFar[2] = static_cast<float>(flags);
        static uint32_t s_loggedFlags = UINT32_MAX;
        if (flags != s_loggedFlags) {
            s_loggedFlags = flags;
            g_session->spaceWarpDebugRearmReadback();
            char msg[200];
            duskVrSnprintf(msg, sizeof(msg),
                           "[dusk::vr] space warp: debug flags=%u (1=negate 2=flipY 4=zeroMv 8=flatDepth 16=flipImage 32=reversedDepth) identityDelta=%d "
                           "near=%.2f far=%.2f units\n",
                           flags, g.vrSpaceWarpDebugIdentityDelta.getValue() ? 1 : 0, nearZ, farZ);
            duskVrLog(msg);
        }
    }
    u.sizes[0] = g_session->spaceWarpMvWidth();
    u.sizes[1] = g_session->spaceWarpMvHeight();
    u.sizes[2] = eyeWidth;
    u.sizes[3] = eyeHeight;

    // App space (the XR reference space) as posed in the game world, in
    // meters: a tracked point p lands at anchor + Ry(yaw) * p * scale
    // (eyePoseToViewMtx), so pose = (anchor / scale, Ry(yaw)). Delta =
    // inv(prev) * cur, the same construction Meta's XrSpaceWarp sample uses.
    const float yaw = sp.smoothTurnYawRad;
    if (g_swPrevPoseValid && !dusk::getSettings().game.vrSpaceWarpDebugIdentityDelta.getValue()) {
        const XrVector3f dWorld{(sp.eyeAnchor.x - g_swPrevAnchor.x) / vr_render::kEyePosScale,
                                (sp.eyeAnchor.y - g_swPrevAnchor.y) / vr_render::kEyePosScale,
                                (sp.eyeAnchor.z - g_swPrevAnchor.z) / vr_render::kEyePosScale};
        extras->appSpaceDeltaPose.position = dusk::vr::rotateYawOnlyXr(dWorld, -g_swPrevYaw);
        const float dYaw = yaw - g_swPrevYaw;
        extras->appSpaceDeltaPose.orientation = XrQuaternionf{0.f, std::sin(dYaw * 0.5f), 0.f, std::cos(dYaw * 0.5f)};
    } else {
        extras->appSpaceDeltaPose = XrPosef{{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    }
    g_swPrevPoseValid = true;
    g_swPrevAnchor = sp.eyeAnchor;
    g_swPrevYaw = yaw;
    // Forward depth in [0,1] between these two distances (meters).
    extras->nearZ = nearZ / vr_render::kEyePosScale;
    extras->farZ = farZ / vr_render::kEyePosScale;

    return g_session->spaceWarpEncode(targets.depth, u);
}
#endif  // DUSK_VR_XR_GRAPHICS_VULKAN
}  // namespace

// Requests the highest refresh rate the headset supports at or below
// game.vrDisplayRefreshRate. Runs every tick but only calls into the
// runtime when the setting changed, so changing it in the menu applies live.
static void applyDisplayRefreshRate(XrSession session) {
    if (g_requestDisplayRefreshRate == nullptr) {
        return;
    }
    const int wanted = dusk::getSettings().game.vrDisplayRefreshRate.getValue();
    if (wanted == g_appliedDisplayRefreshRateSetting) {
        return;
    }
    g_appliedDisplayRefreshRateSetting = wanted;

    uint32_t count = 0;
    if (XR_FAILED(g_enumerateDisplayRefreshRates(session, 0, &count, nullptr)) || count == 0) {
        return;
    }
    std::vector<float> rates(count);
    if (XR_FAILED(g_enumerateDisplayRefreshRates(session, count, &count, rates.data()))) {
        return;
    }
    float best = 0.f;
    for (const float rate : rates) {
        if (rate <= static_cast<float>(wanted) + 0.5f && rate > best) {
            best = rate;
        }
    }
    if (best == 0.f) {
        return;
    }
    const XrResult res = g_requestDisplayRefreshRate(session, best);
    char msg[128];
    std::snprintf(msg, sizeof(msg), "[dusk::vr] display refresh rate: setting %d Hz -> requested %.0f Hz res=%d\n",
                  wanted, best, static_cast<int>(res));
    duskVrLog(msg);
}

static aurora::gfx::ResolvedTargets renderScreenModeGamePass(uint32_t width, uint32_t height,
                                                             bool menuVisible, int eye = 0) {
    view_class* view = dComIfGd_getView();
    if (view == nullptr) {
        return {};
    }

    Mtx44 savedProjection;
    Mtx44 savedProjectionView;
    std::memcpy(savedProjection, view->projMtx, sizeof(savedProjection));
    std::memcpy(savedProjectionView, view->projViewMtx, sizeof(savedProjectionView));
    const float savedAspect = view->aspect;
    const float screenAspect = 16.0f / 9.0f;

    stage_stag_info_class* stagInfo = dComIfGp_getStageStagInfo();
    const float cullFar = stagInfo == nullptr || (dComIfGp_getCameraAttentionStatus(0) & 8)
        ? view->far_
        : static_cast<float>(dStage_stagInfo_GetCullPoint(stagInfo));
    auto restoreCamera = [&] {
        view->aspect = savedAspect;
        std::memcpy(view->projMtx, savedProjection, sizeof(savedProjection));
        std::memcpy(view->projViewMtx, savedProjectionView, sizeof(savedProjectionView));
        j3dSys.setViewMtx(view->viewMtx);
        GXSetProjection(view->projMtx, GX_PERSPECTIVE);
        mDoLib_clipper::setup(view->fovy, savedAspect, view->near_, cullFar);
    };

    view->aspect = screenAspect;
    C_MTXPerspective(view->projMtx, view->fovy, screenAspect, view->near_, view->far_);
#if WIDESCREEN_SUPPORT
    mDoGph_gInf_c::setWideZoomProjection(view->projMtx);
#endif

    // Stereoscopic 3D on Giant Screen (GalaxyQuest model):
    // Offsets camera projection horizontally by ±shear based on IPD and convergence on Link.
    const bool stereo = dusk::getSettings().game.vrScreenModeStereo.getValue();
    if (stereo && eye != 0) {
        const float depthMultiplier = std::clamp(dusk::getSettings().game.vrScreenModeDepth.getValue(), 0.2f, 3.0f);
        // eye == 1 is right eye: shift projection right (+shear); left eye (eye == 0) shifts left (-shear).
        const float shearDir = (eye == 1) ? 0.025f : -0.025f;
        const float shear = shearDir * depthMultiplier;
        // In perspective projection matrix, m0[2] (m[0][2]) offsets the optical center horizontally.
        view->projMtx[0][2] += shear;
    } else if (stereo) {
        const float depthMultiplier = std::clamp(dusk::getSettings().game.vrScreenModeDepth.getValue(), 0.2f, 3.0f);
        const float shear = -0.025f * depthMultiplier;
        view->projMtx[0][2] += shear;
    }

    cMtx_concatProjView(view->projMtx, view->viewMtx, view->projViewMtx);
    mDoLib_clipper::setup(view->fovy, screenAspect, view->near_, cullFar);

    j3dSys.setViewMtx(view->viewMtx);
    GXSetProjection(view->projMtx, GX_PERSPECTIVE);
    // Image-shadow generation opens its own GX framebuffer, so do it before
    // the protected scene pass; the shadow draw itself stays in that pass.
    if (stagInfo != nullptr) {
        dComIfGd_imageDrawShadow(view->viewMtx);
    }

    if (!vr_render::beginScreenModePass(width, height)) {
        restoreCamera();
        return {};
    }

    g_duskVRScreenModePassOpen = true;
    j3dSys.setViewMtx(view->viewMtx);
    GXSetProjection(view->projMtx, GX_PERSPECTIVE);
    dusk::interp::material::replay_models_for_current_view();
    fpcM_DrawIterater((fpcM_DrawIteraterFunc)fpcM_Draw);
    cAPIGph_Painter();
    if (menuVisible) {
        vr_render::drawMenuScreenOverlay();
    }
    aurora::gfx::ResolvedTargets targets = vr_render::endScreenModePass();
    g_duskVRScreenModePassOpen = false;
    restoreCamera();
    return targets;
}

void tick(const dusk::game_clock::FrameTiming& pacing) {
    static bool s_tickInProgress = false;
    TickReentrancyGuard reentrancyGuard(s_tickInProgress);
    if (reentrancyGuard.alreadyRunning()) {
        // TEMP DIAGNOSTIC (remove once confirmed fixed): confirms this is
        // really the mechanism, and how often it's actually happening.
        static int s_reentrantCount = 0;
        char msg[96];
        duskVrSnprintf(msg, sizeof(msg),
            "[dusk::vr::tick] RE-ENTRANT CALL #%d DETECTED -- skipping\n",
            ++s_reentrantCount);
        duskVrLog(msg);
        return;
    }

    // Reset up front: every early-return below (no session, session just
    // stopped, XR wait/begin failure, shouldRender==false, no ready
    // gameplay view) means no stereo draw happened this frame. Only the
    // per-eye loop further down flips this true.
    g_renderedToHeadsetThisFrame = false;
    g_duskVRRenderingToHeadset = false;
    g_duskVREyePassOpen = false;
    g_duskVRScreenModePassOpen = false;
    g_vrShadowsActive = false;
    g_vrShadowRegistrationLocked = false;
    // Recomputed further down on frames that read controller input; an early
    // return must not leave a stale "sword is swinging" armed.
    g_physicalSwordSwingActive = false;
    // VR-menu-gamepad (see vr_menu_gamepad.hpp): FIXED 2026-08-18 -- this
    // used to call neutralizeVrMenuGamepadState() unconditionally right
    // here, every single frame, which turned out to be a real, systemic
    // bug (see MenuGamepadFrameGuard's own comment for the full story) --
    // it generated a genuine press/release cycle on every real VR frame
    // for anything actually held, reaching RmlUi as constant spam ("if I
    // hold down A, it spams the entry on and off"). Replaced with an RAII
    // guard: neutralizes automatically in its destructor, but ONLY if the
    // real per-frame update (further down, where markRealUpdateRan() is
    // called) never ran this frame -- covers every one of tick()'s early-
    // return paths below (no session, session state transitions/teardown,
    // xrWaitFrame/xrBeginFrame failure, shouldRender==false, view-not-
    // ready) automatically, without a manual reset call at each one (see
    // TickReentrancyGuard just above for the identical reasoning, already
    // established in this file for tick()'s own reentrancy flag). It still
    // deliberately does NOT touch the chord gate's hold-to-open/cooldown
    // timer or the stick pulse gate's own phase timer (computeMenuChordGate()/
    // advanceMenuStickPulse() are never called from the neutral path) --
    // THAT state genuinely cannot tolerate an unconditional every-frame
    // call (see the TAKE 2 comment in vr_menu_gamepad.hpp for why: it broke
    // the hold-to-open feature outright the first time this was tried).
    MenuGamepadFrameGuard menuGamepadFrameGuard;
    // Desktop mirror (see the per-eye loop below, where this gets re-set for
    // real): cleared up front like everything else in this block, so any
    // early return between here and the real eye-rendering section (no
    // session, XR failures, no ready gameplay view, etc.) leaves the desktop
    // window on its normal flatscreen fallback instead of stuck showing a
    // stale VR eye from a prior frame/session.
    aurora::gfx::clear_present_source_mirror();
    // Paired with set_force_no_backdrop(true) below, right where the mirror
    // is actually (re-)set for real -- see that call site's comment and
    // aurora::rmlui::set_force_no_backdrop()'s own comment for the real
    // feedback-loop bug this exists to prevent. Reset here alongside the
    // mirror clear for the identical reason: an early return below must not
    // leave this stuck true from a prior frame that DID have the mirror
    // active.
    aurora::rmlui::set_force_no_backdrop(false);

    if (!g_session) {
        logTickReasonOnChange("no-session");
        return;
    }

    // Pump XR events every frame, not just once at startup. A session can
    // transition state mid-session (headset taken off / system overlay
    // taking focus -> STOPPING, resumable; runtime shutting down -> EXITING
    // / LOSS_PENDING, not resumable). STOPPING calls xrEndSession() per spec
    // and marks the session not-running but keeps it alive so a later READY
    // can resume it (see the STOPPING/READY cases below); only genuine
    // teardown (EXITING/LOSS_PENDING) clears g_session so isActive() goes
    // false and the caller falls back permanently to the flatscreen path.
    for (;;) {
        XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
        if (xrPollEvent(g_xrInstance, &event) != XR_SUCCESS) {
            break;
        }
        if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto& stateEvent =
                *reinterpret_cast<const XrEventDataSessionStateChanged*>(&event);
            // Genuinely rare mid-session event (dashboard/system overlay
            // taking focus, headset removed, runtime shutting down) -- not
            // logged at all before now, on any channel. Real DuskLog is
            // exactly right here: this is precisely the kind of thing a
            // real user's "VR randomly stopped working mid-play" report
            // would otherwise leave zero trace of.
            VrLog.info("session state -> {}", static_cast<int>(stateEvent.state));
            if (stateEvent.state == XR_SESSION_STATE_STOPPING) {
                // FIXED this session: STOPPING is not permanent per the
                // OpenXR spec -- it just means "stop submitting frames and
                // call xrEndSession() for now", e.g. a system
                // overlay/dashboard taking focus (plausibly triggered by the
                // save-file UI's hitch). Used to null g_session here, which
                // made the `if (!g_session) return;` above stop this whole
                // loop from ever running again -- so a later READY was never
                // even seen and VR died silently while the flatscreen path
                // kept going untouched. Now we just mark it stopped and keep
                // the session/swapchain alive so READY (below) can resume it.
                xrEndSession(g_session->session());
                g_sessionRunning = false;
            } else if (stateEvent.state == XR_SESSION_STATE_READY) {
                // Mirror of waitForSessionReadyAndBegin()'s startup case --
                // the runtime wants us to (re)begin rendering.
                if (!g_sessionRunning) {
                    XrSessionBeginInfo resumeInfo{XR_TYPE_SESSION_BEGIN_INFO};
                    resumeInfo.primaryViewConfigurationType =
                        XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    g_sessionRunning =
                        XR_SUCCEEDED(xrBeginSession(g_session->session(), &resumeInfo));
                    // The runtime may drop the requested rate across a
                    // stop/start; ask again on the next tick.
                    g_appliedDisplayRefreshRateSetting = -1;
                }
            } else if (stateEvent.state == XR_SESSION_STATE_EXITING ||
                       stateEvent.state == XR_SESSION_STATE_LOSS_PENDING) {
                // Genuine teardown -- the runtime is not coming back for
                // this session. Detach the VR-menu-gamepad here too (not on
                // STOPPING, the resumable case -- see vr_menu_gamepad.hpp's
                // detachVrMenuGamepad() comment).
                detachVrMenuGamepad();
                // Let the (now possibly visible again) window present
                // normally -- see startup()'s matching suppression.
                aurora::gfx::set_surface_present_suppressed(false);
                g_session = nullptr;
                g_sessionRunning = false;
                g_duskVRSessionActive = false;
                return;
            }
        }
    }

    if (!g_session || !g_sessionRunning) {
        // Session exists but is currently stopped (between STOPPING and the
        // next READY) -- nothing to render this frame, but keep coming back
        // so the event pump above keeps running and can see READY.
        logTickReasonOnChange("session-not-running");
        return;
    }

    applyDisplayRefreshRate(g_session->session());

    // --- wait for the runtime to tell us the predicted display time for this frame ---
    XrFrameWaitInfo waitInfo{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState frameState{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(g_session->session(), &waitInfo, &frameState))) {
        logTickReasonOnChange("xrWaitFrame-failed");
        duskVrLog("[dusk::vr::tick] FAILED: xrWaitFrame\n");
        return;
    }
    g_session->setFrameState(frameState);
    // Live-adjustable universal VR gamma compensation (see vr_xr_submit.hpp's
    // kSteamVrGammaCompensationExponent comment, 2026-08-16) -- read here
    // once per frame on the main thread and cached on Session, since
    // encoderTaskCallback() consults it later from the render worker thread.
    g_session->setGammaCompensationMultiplier(dusk::getSettings().game.vrGammaCompensation.getValue());
    // Independent SteamVR-only exponent (2026-08-16 follow-up, see
    // vr_xr_submit.hpp's steamVrGammaExponent_ comment) -- deliberately a
    // separate call/separate ConfigVar from the one above, never coupled.
    g_session->setSteamVrGammaCompensationExponent(
        dusk::getSettings().game.vrGammaCompensationSteamVr.getValue());

    XrFrameBeginInfo beginInfo{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(g_session->session(), &beginInfo))) {
        logTickReasonOnChange("xrBeginFrame-failed");
        duskVrLog("[dusk::vr::tick] FAILED: xrBeginFrame\n");
        return;
    }

    // shouldRender: runtime may ask us to skip rendering (e.g. headset not worn)
    // but we must still call xrEndFrame with layerCount=0 to keep the frame loop alive.
    if (!frameState.shouldRender) {
        logTickReasonOnChange("shouldRender-false");
        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = 0;
        endInfo.layers = nullptr;
        xrEndFrame(g_session->session(), &endInfo);
        return;
    }

    // NEW this session -- the actual crash fix: dComIfGd_getView() can
    // legitimately return nullptr when tick() runs before real gameplay has
    // started (title/loading screen). beginEye() used to guard this with
    // assert(), which is compiled out under RelWithDebInfo's NDEBUG, so it
    // was crashing on a null write instead of catching it. Same
    // empty-frame pattern as the shouldRender==false case above -- keep
    // the XR frame loop alive, just don't render anything yet.
    if (!vr_render::isViewReady()) {
        logTickReasonOnChange("view-not-ready");
        // TEMP DIAGNOSTIC (v8, remove once confirmed working): log once so
        // we can confirm this is really what's happening rather than
        // inferring it from the crash site alone.
        static bool loggedOnce = false;
        if (!loggedOnce) {
            duskVrLog("[dusk::vr::tick] view not ready yet (dComIfGd_getView() == nullptr) -- skipping VR render this frame\n");
            loggedOnce = true;
        }
        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = 0;
        endInfo.layers = nullptr;
        xrEndFrame(g_session->session(), &endInfo);
        return;
    }

    // Past this point isViewReady() already returned true (see the check
    // above), so this frame really is drawing stereo eyes into the headset.
    logTickReasonOnChange("rendering-normally");
    g_renderedToHeadsetThisFrame = true;
    g_duskVRRenderingToHeadset = true;
    const bool screenMode = dusk::getSettings().game.vrScreenMode.getValue();

    const XrTime time = g_session->predictedDisplayTime();
    const XrSpace base = g_session->localSpace();

    // Must run once per frame before locating the grip spaces below -- an
    // action's/action space's pose is only as fresh as the last
    // xrSyncActions call. Failure (e.g. XR_SESSION_NOT_FOCUSED, briefly
    // possible right after startup) isn't fatal here: locateSpace() already
    // has no special handling for a stale/untracked pose, same as it's
    // always had for g_viewSpace.
    if (g_handActionSet != XR_NULL_HANDLE) {
        XrActiveActionSet activeSet{g_handActionSet, XR_NULL_PATH};
        XrActionsSyncInfo syncInfo{XR_TYPE_ACTIONS_SYNC_INFO};
        syncInfo.countActiveActionSets = 1;
        syncInfo.activeActionSets = &activeSet;
        xrSyncActions(g_session->session(), &syncInfo);
    }

    const XrPosef hmdPose = locateSpace(g_viewSpace, base, time);
    const XrPosef rightPose = locateSpace(g_rightGripSpace, base, time);
    const XrPosef leftPose = locateSpace(g_leftGripSpace, base, time);
    const XrPosef rightAimPose = locateSpace(g_rightAimSpace, base, time);
    const XrPosef leftAimPose = locateSpace(g_leftAimSpace, base, time);

    // --- gameplay controller input (buttons/axes -> PADStatus) ---
    // NEW (2026-08-03, per explicit user request "set up the quest 3
    // controllers as an actual controller"): reads the button/axis actions
    // synced above and merges them into the game's normal pad pipeline via
    // PADSetVirtualStatus() -- the same mechanism the existing touch-screen
    // overlay already uses (see touch_controls.cpp's TouchControls::
    // sync_virtual_input()). PADRead() (extern/aurora/lib/dolphin/pad/
    // pad.cpp) merges whatever's set here into the real controller-port
    // status every frame, so mDoCPd_c::getTrigA/getHoldX/getStickX(...) --
    // what d_a_alink.cpp and the rest of gameplay actually read -- see it
    // with zero actor-code changes.
    //
    // KNOWN LATENCY: mDoCPd_c::read() runs earlier in the frame, inside the
    // sim-tick loop in m_Do_main.cpp, BEFORE dusk::vr::tick() (this
    // function). Whatever's set here isn't consumed until next frame's sim
    // tick(s) -- one frame (~11-16ms at typical VR refresh rates) of extra
    // input latency, not perceptible for buttons/movement. Not addressed
    // here; would need restructuring where OpenXR input is read relative to
    // the main loop's phases, bigger than this pass's scope.
    //
    // KNOWN OVERLAP: touch_controls.cpp's virtual pad also targets
    // PAD_CHAN0 (same port PAD_1/gameplay reads) -- if the touch overlay AND
    // VR were both actively injecting input the same frame, whichever runs
    // later in the frame wins rather than merging. Not a real-world
    // scenario (can't touch a screen overlay while wearing a headset) so
    // not guarded against here.
    //
    // Mapping -- REVISED 2026-08-05 per explicit user request ("add smooth
    // camera rotation to the right stick and also unbind the C stick"),
    // superseding this comment block's previous version (still visible in
    // git history) for the right-thumbstick entry only. No longer mirrors
    // the default Xbox-controller layout 1:1 -- see the individual entries
    // below for what moved where and why:
    //   left thumbstick  -> main stick (movement) -- unchanged
    //   right thumbstick -> VR smooth-turn (see vr_smooth_turn.hpp), NOT
    //                        the C-stick/substick anymore. Right thumbstick
    //                        used to feed padStatus.substickX/Y directly
    //                        (the game's normal C-stick, which smoothly
    //                        orbits the flatscreen third-person camera) --
    //                        removed per the user's explicit "unbind the C
    //                        stick" request. The smooth-turn yaw offset
    //                        this reads instead is also added into
    //                        daAlink_c's mMoveAngle (d_a_alink.cpp, VR-
    //                        gated) so movement direction stays consistent
    //                        with the rotated view -- see
    //                        dusk::vr::getSmoothTurnYawRad()'s call site
    //                        there.
    //   left trigger     -> analog L -- unchanged
    //   right A click    -> A (context action) -- unchanged
    //   right B click    -> B (attack) -- unchanged -- ALSO triggered by
    //                        the swing-gesture detector below, so swinging
    //                        the controller like a sword is an additional
    //                        way to attack, not instead of the button
    //   left menu click  -> Start (pause) -- unchanged
    //   right stick click -> Start (pause) -- unchanged (added 2026-08-04,
    //                        earlier same day as this revision)
    //   right squeeze    -> X (was Z)
    //   right trigger    -> Y, digital only -- no analog value written
    //                        anymore, unlike the old analog-R mapping this
    //                        replaced
    //   left squeeze     -> analog R / raise shield (2026-08-13 per explicit
    //                        user request "bind R to the squeeze button on
    //                        the left controller") -- was UNBOUND; the
    //                        user's earlier stated plan to eventually
    //                        replace R with a physical movement gesture
    //                        instead was superseded by this simpler request.
    //                        Mirrors left trigger's own analog-L pattern
    //                        below (continuous 0-255 value + the digital
    //                        bit, gated on the same low deadzone) rather
    //                        than X's binary squeeze-threshold gate, since
    //                        raising the shield is the kind of thing that
    //                        plausibly wants an analog feel like L's aiming
    //                        does, not just an on/off press.
    //   left X click     -> D-pad right (was D-pad left as of the revision
    //                        above, was X before that -- changed again
    //                        same day per explicit user request "change x
    //                        dpad left to dpad right")
    //   left Y click     -> D-pad up (was Y)
    //   left stick click -> Z (was D-pad right, added earlier the same day
    //                        as this revision -- D-pad right is no longer
    //                        UNBOUND as of the change above, it's now fed
    //                        by left X click instead)
    auto getFloatAction = [&](XrAction action, XrPath subactionPath) -> float {
        XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
        info.action = action;
        info.subactionPath = subactionPath;
        XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
        xrGetActionStateFloat(g_session->session(), &info, &state);
        return state.isActive ? state.currentState : 0.f;
    };
    auto getBoolAction = [&](XrAction action, XrPath subactionPath) -> bool {
        XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
        info.action = action;
        info.subactionPath = subactionPath;
        XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
        xrGetActionStateBoolean(g_session->session(), &info, &state);
        return state.isActive && state.currentState;
    };
    auto getVec2Action = [&](XrAction action, XrPath subactionPath) -> XrVector2f {
        XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
        info.action = action;
        info.subactionPath = subactionPath;
        XrActionStateVector2f state{XR_TYPE_ACTION_STATE_VECTOR2F};
        xrGetActionStateVector2f(g_session->session(), &info, &state);
        return state.isActive ? state.currentState : XrVector2f{0.f, 0.f};
    };

    const float leftTrigger = getFloatAction(g_triggerValueAction, g_leftHandPath);
    const float rightTrigger = getFloatAction(g_triggerValueAction, g_rightHandPath);
    const float rightSqueeze = getFloatAction(g_squeezeValueAction, g_rightHandPath);
    const float leftSqueeze = getFloatAction(g_squeezeValueAction, g_leftHandPath);
    const XrVector2f leftStick = getVec2Action(g_thumbstickAction, g_leftHandPath);
    const XrVector2f rightStick = getVec2Action(g_thumbstickAction, g_rightHandPath);

    // Steam Frame: every button drives its standard gamepad counterpart
    // instead of the Touch layout above:
    //   A/B/X/Y, D-pad -> same      LT/RT -> L/R (analog)   RB -> Z
    //   Menu -> Start               View -> Dusklight menu  LB -> menu tab
    // Grips only do the physical gestures, and left stick click only the
    // view-toggle chord. Right stick click stays a second Start in case
    // SteamVR keeps the Menu button to itself. The gamepad actions are read
    // on every controller (users can bind them in SteamVR); only the Frame
    // profile turns the Touch trigger/grip/stick-click buttons off.
    auto isFrameProfile = [&](XrPath hand) {
        if (g_frameProfilePath == XR_NULL_PATH) return false;
        XrInteractionProfileState state{XR_TYPE_INTERACTION_PROFILE_STATE};
        return XR_SUCCEEDED(xrGetCurrentInteractionProfile(g_session->session(), hand, &state)) &&
               state.interactionProfile == g_frameProfilePath;
    };
    const bool gamepadLayout = isFrameProfile(g_leftHandPath) || isFrameProfile(g_rightHandPath);
    {
        static bool s_wasGamepadLayout = false;
        if (gamepadLayout != s_wasGamepadLayout) {
            s_wasGamepadLayout = gamepadLayout;
            duskVrLog(gamepadLayout ? "[dusk::vr] controller layout: gamepad (Steam Frame)\n"
                                    : "[dusk::vr] controller layout: Touch\n");
        }
    }
    auto padHeld = [&](XrAction action) { return getBoolAction(action, XR_NULL_PATH); };
    const float padLeftTrigger = getFloatAction(g_gamepadActions.leftTrigger, XR_NULL_PATH);
    const float padRightTrigger = getFloatAction(g_gamepadActions.rightTrigger, XR_NULL_PATH);
    const bool padXHeld = padHeld(g_gamepadActions.x);
    const bool padYHeld = padHeld(g_gamepadActions.y);
    const bool padStartHeld = padHeld(g_gamepadActions.start);
    VrMenuGamepadExtras padExtras;
    padExtras.dpadUp = padHeld(g_gamepadActions.dpadUp);
    padExtras.dpadDown = padHeld(g_gamepadActions.dpadDown);
    padExtras.dpadLeft = padHeld(g_gamepadActions.dpadLeft);
    padExtras.dpadRight = padHeld(g_gamepadActions.dpadRight);
    padExtras.leftBumper = padHeld(g_gamepadActions.leftBumper);
    padExtras.rightBumper = padHeld(g_gamepadActions.rightBumper);
    padExtras.back = padHeld(g_gamepadActions.back);

    const bool rightAHeld =
        getBoolAction(g_primaryClickAction, g_rightHandPath) || padHeld(g_gamepadActions.a);
    const bool leftXHeld = getBoolAction(g_primaryClickAction, g_leftHandPath);
    const bool rightBHeld =
        getBoolAction(g_secondaryClickAction, g_rightHandPath) || padHeld(g_gamepadActions.b);
    const bool leftYHeld = getBoolAction(g_secondaryClickAction, g_leftHandPath);
    const bool leftMenuHeld = getBoolAction(g_menuClickAction, g_leftHandPath) || padStartHeld;
    const bool rightStickClickHeld = getBoolAction(g_stickClickAction, g_rightHandPath);
    const bool leftStickClickHeld = getBoolAction(g_stickClickAction, g_leftHandPath);

    // VR-menu-gamepad, plan step 3 (see vr_menu_gamepad.hpp) -- now wires
    // navigation too, on top of step 2's menu-open chord: left thumbstick
    // moves the selection (up/down/left/right), right A confirms, right B
    // backs out/cancels. All already computed above for gameplay --
    // reused as-is, no new OpenXR action reads. dusk::ui::input.cpp's own
    // PADBlockInput(any_document_visible()) already zeroes GAMEPLAY's
    // reading of these same inputs whenever a document is visible, so
    // there's no conflict on that side.
    //
    // leftStick.x/y are fed into updateVrMenuGamepadState() UNCONDITIONALLY
    // below (v7 design, see vr_menu_gamepad.hpp's "Left-stick handling"
    // history comment) -- the stuck-right bug this used to be gated
    // against is instead fixed here, directly, via a one-shot reset on the
    // real menu-closed->open transition. Deliberately a plain function-
    // local static, touched ONLY from this real per-frame call site --
    // never from neutralizeVrMenuGamepadState(), so it can't suffer the
    // same "corrupted by the unconditional every-frame neutralize call"
    // bug class that hit the hold-to-open timer and (per the user's own
    // A/B report) very likely the stick smoothing too.
    const bool menuVisible = dusk::ui::any_document_visible();
    {
        static bool s_menuWasVisibleLastRealFrame = false;
        if (menuVisible && !s_menuWasVisibleLastRealFrame) {
            resetMenuStickPulseState();
        }
        s_menuWasVisibleLastRealFrame = menuVisible;
    }
    updateVrMenuGamepadPlayerIndex();
    // Right stick (up/down) scrolls the menu's reading pane -- a settings
    // entry's description, e.g. VR GESTURE INSTRUCTIONS -- which a VR
    // controller otherwise can't scroll. Not menu navigation (the left stick).
    if (menuVisible) {
        constexpr float kScrollDeadzone = 0.2f;
        constexpr float kScrollDpPerSec = 900.f;  // at full deflection
        const float y = rightStick.y;
        if (std::abs(y) > kScrollDeadzone) {
            const float t = (std::abs(y) - kScrollDeadzone) / (1.f - kScrollDeadzone);
            // Stick up = scroll toward the top.
            dusk::ui::scroll_reading_pane((y > 0.f ? -1.f : 1.f) * t * kScrollDpPerSec *
                                          pacing.dt);
        }
    }
    // RE-ENABLED 2026-08-18 to test vr_menu_gamepad.hpp's v8 navigation
    // redesign (dominant-axis selection + a pulse gate fully decoupled
    // from neutralizeVrMenuGamepadState() -- see that header's "Left-stick
    // handling" history comment for the full v1-v8 trail). Previously
    // disabled 2026-08-17 after seven failed rounds; re-enable/disable by
    // flipping kMenuChordDisabled below if this round also needs reverting.
    constexpr bool kMenuChordDisabled = false;
    const bool menuChordHeldForGate = kMenuChordDisabled ? false : (leftMenuHeld || rightStickClickHeld);
    const float menuChordTriggerForGate = kMenuChordDisabled ? 0.f : rightTrigger;
    updateVrMenuGamepadState(leftStick.x, leftStick.y, rightAHeld, rightBHeld,
                              menuChordHeldForGate, menuChordTriggerForGate,
                              pacing.dt, padExtras);
    // Tells menuGamepadFrameGuard (top of tick()) a real update ran this
    // frame, so its destructor must NOT also neutralize -- see that
    // guard's own comment for the systemic press/release-spam bug this
    // prevents.
    menuGamepadFrameGuard.markRealUpdateRan();

    // Swing-gesture -> attack, LEFT hand: added 2026-08-05 per explicit user
    // request ("swinging your left hand in front of you acts as pressing the
    // b button"). A right-hand SWORD-swing version of this was drafted
    // 2026-08-03 then explicitly deferred (see git history: fixed a dead
    // `!pacing.is_interpolating` gate that meant the detector's own
    // `.update()` had never actually run, then pulled the wiring back out
    // without having tested it) -- the detector/vr_swing_detector.hpp were
    // left in place specifically so this didn't need to be re-derived from
    // scratch, and were later repurposed as g_rightThrust (below) for the
    // actually-requested right-hand gesture (shield bash), not sword
    // attacks. Using the LEFT hand for the SWORD gesture specifically is
    // deliberate, not arbitrary: section 16 of vr-mod-notes established the
    // sword is Link's LEFT-hand item (mLeftItemJntNo), so swinging the hand
    // that's actually holding the sword is the physically-intuitive gesture,
    // where a right-hand swing never would have been.
    //
    // vr_combat::SwingDetector is engine-agnostic (see vr_swing_detector.hpp)
    // and only needs a position + monotonic timestamp per frame -- feed it
    // the left grip pose already located above and the frame's predicted
    // display time (XrTime is int64 nanoseconds; converting to seconds here
    // is just for the detector's dt math, no epoch meaning is assumed
    // anywhere). `triggered` is a one-frame edge (the detector itself
    // enforces a cooldown + must-drop-below-resetSpeed-to-rearm hysteresis so
    // one swing can't repeat-fire).
    //
    // "Swap Sword/Shield Hands" VR setting (2026-08-20): when on, the sword
    // now tracks the RIGHT controller (see vr_link_visibility.hpp's
    // refreshTrackedItemMtxLive()) -- so the SWING gesture that triggers a
    // sword attack needs to follow suit and read the RIGHT controller's
    // motion instead, or the hand actually holding the sword wouldn't be
    // the one that can swing it. `g_leftSwing`/`g_rightThrust` stay tied to
    // their ACTIONS (swing->B/attack, thrust->R/bash) regardless -- only
    // which physical controller's pose feeds each detector swaps.
    const bool swapSwordShieldHands = dusk::getSettings().game.vrSwapSwordShieldHands.getValue();
    const XrPosef& swordSwingSourcePose = swapSwordShieldHands ? rightPose : leftPose;
    const XrPosef& shieldThrustSourcePose = swapSwordShieldHands ? leftPose : rightPose;
    const vr_combat::Pose leftSwingPose{
        {swordSwingSourcePose.position.x, swordSwingSourcePose.position.y, swordSwingSourcePose.position.z},
        static_cast<double>(time) * 1e-9};
    const vr_combat::SwingEvent leftSwingEvent = g_leftSwing.update(leftSwingPose);
    // While the physical boomerang is ready, hand motions mean throw/aim, so
    // the sword-swing and shield-bash gestures below stay out of the way.
    const bool boomerangReady = !screenMode && vr_link::isPhysicalBoomerangReady();
    // Physical Dominion Rod: while the rod is out, a swing of the rod (sword)
    // hand throws the orb (or commands the statue under control); meanwhile
    // it doesn't press B (which would draw the sword).
    const bool copyRodReady = !screenMode && vr_link::isPhysicalCopyRodReady();
    const bool copyRodOwnsSwing = !screenMode && vr_link::isPhysicalCopyRodSwingable();
    vr_link::updatePhysicalCopyRodSwing(copyRodOwnsSwing && leftSwingEvent.triggered, pacing.dt);

    // Physical sheathing: the sword hand's grip at its shoulder draws or puts
    // away the sword (vr_link::updatePhysicalSheathState()). Meanwhile that
    // grip's usual button (R on the left, X on the right) stays off.
    const bool sheathHoldsGrip = vr_link::updatePhysicalSheathState(
        !screenMode, hmdPose, swordSwingSourcePose, swapSwordShieldHands,
        swapSwordShieldHands ? rightSqueeze : leftSqueeze, pacing.dt);
    const bool sheathHoldsLeftSqueeze = sheathHoldsGrip && !swapSwordShieldHands;
    const bool sheathHoldsRightSqueeze = sheathHoldsGrip && swapSwordShieldHands;

    // Physical bottle: drink/pour gestures and the empty-bottle swing, all on
    // the left hand (vr_link::updatePhysicalBottleState()). While a bottle is
    // out, the swing/thrust gestures below don't press B or R.
    const vr_combat::SwingEvent bottleSwingEvent = g_bottleSwing.update(
        {{leftPose.position.x, leftPose.position.y, leftPose.position.z}, static_cast<double>(time) * 1e-9});
    const bool bottleOwnsGestures = vr_link::updatePhysicalBottleState(
        !screenMode, hmdPose, leftPose, rightPose, dusk::vr::getSmoothTurnYawRad(), bottleSwingEvent.triggered,
        static_cast<float>(pacing.dt));
    if (vr_link::consumeBottleHapticEvent() != 0) {
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = g_hapticAction;
        info.subactionPath = g_leftHandPath;
        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
        vib.duration = 20'000'000;  // ns
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = 0.3f;
        xrApplyHapticFeedback(g_session->session(), &info, reinterpret_cast<const XrHapticBaseHeader*>(&vib));
    }
    // Cork: light tap on the right hand when it takes hold, stronger when it comes out.
    if (const int corkEvent = vr_link::consumeBottleCorkHapticEvent(); corkEvent != 0) {
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = g_hapticAction;
        info.subactionPath = g_rightHandPath;
        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
        vib.duration = corkEvent == 2 ? 40'000'000 : 15'000'000;  // ns
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = corkEvent == 2 ? 0.6f : 0.25f;
        xrApplyHapticFeedback(g_session->session(), &info, reinterpret_cast<const XrHapticBaseHeader*>(&vib));
    }

    // FIX (2026-08-13) -- user report: "swinging fast left and right
    // repeatedly is the equivalent of pressing B repeatedly on a
    // controller, and it did not attack repeatedly" -- ruled out (by the
    // user, correctly) that this is Link's own attack-animation lock, since
    // mashing the REAL button does attack repeatedly. A fresh
    // [dusk::vr::swingdiag] capture (round 4's resetSpeed fix already
    // landed) showed the detector itself firing frequently and reliably
    // throughout continuous swinging, so the gap is downstream of
    // detection. Root cause: this file's own "KNOWN LATENCY" comment
    // (above, at the wantsVirtualPad block) already documents that
    // mDoCPd_c::read() -- the actual game-logic button read -- runs on the
    // ~30Hz SIM-TICK loop, BEFORE dusk::vr::tick() (this function) even
    // runs that frame. A REAL held button stays "on" across many real
    // frames (the physical trigger/click is genuinely held), so SOME sim
    // tick is guaranteed to see it -- but leftSwingEvent.triggered was
    // previously OR'd into PAD_BUTTON_B for exactly ONE real frame
    // (~15-20ms at this project's typical VR framerate), which is SHORTER
    // than the ~33ms gap between sim-tick reads. A one-frame pulse has a
    // real chance of landing entirely in the dead zone between two sim
    // ticks and never being read at all -- independently, per swing,
    // explaining both "sometimes the first one lands" (luck of frame
    // alignment) and "repeated fast swings don't" (each one separately
    // rolls the same bad odds). Fix: latch the swing-triggered B press
    // for a short WALL-CLOCK duration instead of a single frame, long
    // enough to comfortably span at least one (with margin, several)
    // sim-tick reads -- same effect a real held button already gets for
    // free. 100ms is ~3x a 30Hz sim-tick period; short enough to still
    // read as instantaneous to the player, same as how a real quick
    // button tap already produces a many-real-frame-long "held" pulse
    // rather than a true single-frame one.
    constexpr double kSwingButtonHoldSec = 0.1;
    static double s_leftSwingButtonHoldRemaining = 0.0;
    if (screenMode) {
        s_leftSwingButtonHoldRemaining = 0.0;
    } else if (leftSwingEvent.triggered && !boomerangReady && !bottleOwnsGestures && !copyRodOwnsSwing) {
        s_leftSwingButtonHoldRemaining = kSwingButtonHoldSec;
    } else {
        s_leftSwingButtonHoldRemaining =
            std::max(0.0, s_leftSwingButtonHoldRemaining - static_cast<double>(pacing.dt));
    }
    const bool physicalSword = !screenMode && dusk::getSettings().game.vrPhysicalSword.getValue();
    // Physical sword mode: the swing gesture no longer presses B. Instead the
    // sword's own hitbox is live while the sword hand is moving fast (see
    // daAlink_c::setAtCollision()). The real B button still attacks.
    const bool leftSwingButtonHeld = !physicalSword && s_leftSwingButtonHoldRemaining > 0.0;

    // Sword-hand speed in tracking space (so walking and smooth turning don't
    // count as swinging). Arms at the swing gesture's own trigger speed and
    // disarms once the hand slows down, with hysteresis so it doesn't flicker
    // right at the threshold. The hold latch guarantees at least one ~30Hz
    // sim tick sees even a very short swing -- same reason the B latch above
    // exists.
    {
        constexpr float kArmSpeed = 2.2f;        // m/s, = g_leftSwing.triggerSpeed
        constexpr float kDisarmSpeed = 1.5f;     // m/s
        constexpr float kMaxPlausibleSpeed = 15.0f;  // tracking-glitch reject
        constexpr double kActiveHoldSec = 0.1;
        static bool s_hasPrev = false;
        static XrVector3f s_prevPos{};
        static double s_prevTimeSec = 0.0;
        static bool s_armed = false;
        static double s_holdRemaining = 0.0;

        const double nowSec = static_cast<double>(time) * 1e-9;
        const XrVector3f& pos = swordSwingSourcePose.position;
        if (!physicalSword) {
            s_hasPrev = false;
            s_armed = false;
            s_holdRemaining = 0.0;
        } else if (s_hasPrev && nowSec > s_prevTimeSec) {
            const float dx = pos.x - s_prevPos.x;
            const float dy = pos.y - s_prevPos.y;
            const float dz = pos.z - s_prevPos.z;
            const float speed = static_cast<float>(std::sqrt(dx * dx + dy * dy + dz * dz) /
                                                   (nowSec - s_prevTimeSec));
            if (speed > kMaxPlausibleSpeed) {
                // ignore the sample, keep current state
            } else if (speed >= kArmSpeed) {
                s_armed = true;
            } else if (speed < kDisarmSpeed) {
                s_armed = false;
            }
            s_holdRemaining = s_armed ? kActiveHoldSec
                                      : std::max(0.0, s_holdRemaining - static_cast<double>(pacing.dt));
        }
        if (physicalSword) {
            s_prevPos = pos;
            s_prevTimeSec = nowSec;
            s_hasPrev = true;
        }
        g_physicalSwordSwingActive = physicalSword && (s_armed || s_holdRemaining > 0.0);
    }

    // Thrust-gesture -> shield bash, RIGHT hand: added 2026-08-13 per
    // explicit user request ("if you thrust the right controller it should
    // press R basically, as R is shield bash"). Same vr_combat::SwingDetector
    // machinery as the left-hand sword gesture above, fed
    // shieldThrustSourcePose (rightPose normally, swapped to leftPose when
    // "Swap Sword/Shield Hands" is on -- see swordSwingSourcePose's own
    // comment above, same reasoning).
    const vr_combat::Pose rightThrustPose{
        {shieldThrustSourcePose.position.x, shieldThrustSourcePose.position.y,
         shieldThrustSourcePose.position.z},
        static_cast<double>(time) * 1e-9};
    const vr_combat::SwingEvent rightThrustEvent = g_rightThrust.update(rightThrustPose);

    // Physical Boomerang: a fast right-hand motion throws while it's ready.
    // Must head roughly toward where the left controller points, so pulling
    // the hand back to wind up doesn't throw early. Both are in raw tracking
    // space, hence no smooth-turn yaw on the aim direction.
    {
        constexpr float kBoomerangThrowMinForwardDot = 0.2f;
        static XrVector3f s_prevThrowHandPos = rightPose.position;
        const XrVector3f handDelta{rightPose.position.x - s_prevThrowHandPos.x,
                                   rightPose.position.y - s_prevThrowHandPos.y,
                                   rightPose.position.z - s_prevThrowHandPos.z};
        s_prevThrowHandPos = rightPose.position;
        const vr_combat::SwingEvent throwEvent = g_boomerangThrow.update(
            {{rightPose.position.x, rightPose.position.y, rightPose.position.z},
             static_cast<double>(time) * 1e-9});
        const vr_link::Vec3f aim = vr_link::computeControllerAimForward(leftAimPose, 0.f);
        const float deltaLen = std::sqrt(handDelta.x * handDelta.x + handDelta.y * handDelta.y +
                                         handDelta.z * handDelta.z);
        const float along = handDelta.x * aim.x + handDelta.y * aim.y + handDelta.z * aim.z;
        vr_link::updatePhysicalBoomerangThrow(
            boomerangReady && throwEvent.triggered && deltaLen > 0.f &&
                along >= kBoomerangThrowMinForwardDot * deltaLen,
            pacing.dt);
    }

    // "Manual Reeling" (game.vrManualReel): while fishing, winding the right
    // hand in circles reels in (d_a_mg_rod.cpp reads getManualReelSpeed()
    // alongside its hold-B reel). A circle is measured by how fast the hand's
    // (smoothed) velocity turns, which works in any plane and ignores
    // straight back-and-forth motion: a reversal passes through low speed,
    // where nothing is counted. Only the hand NOT holding the rod
    // (vr_link::isFishingRodInLeftHand(); the inventory rod is in the right
    // hand), in raw tracking space, so sweeping the rod, walking and turning
    // don't reel.
    // Speed maps kReelStartRevPerSec..kReelFullRevPerSec to the game's two
    // reel speeds, 5 (B) .. 15 (D-pad down).
    {
        constexpr float kReelVelSmoothSec = 0.04f;
        constexpr float kReelMinHandSpeed = 0.25f;     // m/s, slower motion isn't counted
        constexpr float kReelMaxTurnPerFrame = 1.0f;   // rad; more is a reversal, not a circle
        constexpr float kReelRateSmoothSec = 0.25f;
        constexpr float kReelStartRevPerSec = 0.6f;
        constexpr float kReelFullRevPerSec = 1.6f;
        static XrVector3f s_prevPos{};
        static bool s_hasPrevPos = false;
        static XrVector3f s_vel{};
        static XrVector3f s_prevVel{};
        static bool s_prevVelValid = false;
        static float s_revPerSec = 0.0f;

        const float dt = static_cast<float>(pacing.dt);
        const bool reelActive = !screenMode && dusk::getSettings().game.vrManualReel.getValue() &&
                                dusk::vr::isFishingRodActive() && dt > 0.0f;
        if (!reelActive) {
            s_hasPrevPos = false;
            s_prevVelValid = false;
            s_vel = XrVector3f{};
            s_revPerSec = 0.0f;
            dusk::vr::g_manualReelSpeed = 0.0f;
        } else {
            // Crank with the hand that isn't holding the rod.
            const XrVector3f pos =
                vr_link::isFishingRodInLeftHand() ? rightPose.position : leftPose.position;
            float turnRad = 0.0f;
            if (s_hasPrevPos) {
                const float a = 1.0f - std::exp(-dt / kReelVelSmoothSec);
                s_vel.x += ((pos.x - s_prevPos.x) / dt - s_vel.x) * a;
                s_vel.y += ((pos.y - s_prevPos.y) / dt - s_vel.y) * a;
                s_vel.z += ((pos.z - s_prevPos.z) / dt - s_vel.z) * a;
                const float speed = std::sqrt(s_vel.x * s_vel.x + s_vel.y * s_vel.y + s_vel.z * s_vel.z);
                if (speed > kReelMinHandSpeed) {
                    if (s_prevVelValid) {
                        const float prevSpeed = std::sqrt(s_prevVel.x * s_prevVel.x +
                                                          s_prevVel.y * s_prevVel.y +
                                                          s_prevVel.z * s_prevVel.z);
                        const float c = std::clamp((s_vel.x * s_prevVel.x + s_vel.y * s_prevVel.y +
                                                    s_vel.z * s_prevVel.z) / (speed * prevSpeed),
                                                   -1.0f, 1.0f);
                        const float angle = std::acos(c);
                        if (angle <= kReelMaxTurnPerFrame) turnRad = angle;
                    }
                    s_prevVel = s_vel;
                    s_prevVelValid = true;
                } else {
                    s_prevVelValid = false;
                }
            }
            s_prevPos = pos;
            s_hasPrevPos = true;

            const float instRevPerSec = turnRad / dt / (2.0f * 3.14159265f);
            s_revPerSec += (instRevPerSec - s_revPerSec) * (1.0f - std::exp(-dt / kReelRateSmoothSec));
            if (s_revPerSec >= kReelStartRevPerSec) {
                const float t = std::clamp((s_revPerSec - kReelStartRevPerSec) /
                                               (kReelFullRevPerSec - kReelStartRevPerSec),
                                           0.0f, 1.0f);
                dusk::vr::g_manualReelSpeed = 5.0f + t * 10.0f;
            } else {
                dusk::vr::g_manualReelSpeed = 0.0f;
            }
        }
    }

    // Getting a shield bash to actually register is a genuinely different
    // problem than the sword's B-latch fix above, not just a copy-paste of
    // it. Traced the real game logic first rather than assuming (d_a_alink.cpp):
    // shield bash fires via daAlink_c::spActionTrigger() -> itemTriggerCheck(
    // BTN_R) -> mItemTrigger & BTN_R, and mItemTrigger's BTN_R bit is only
    // ever set by mDoCPd_c::getTrigLockR(PAD_1) -- a genuine RISING-EDGE
    // detector (0->1 transition only), not a hold check. Raising the shield
    // (below, driven by left squeeze) already holds PAD_TRIGGER_R
    // CONTINUOUSLY the whole time the shield is up -- so if the player is
    // already blocking (very likely; that's the normal way you'd want to
    // then bash) and just thrusts the right controller, R never actually
    // goes 0->1 from the game's point of view (it was already 1), so a bash
    // would never fire no matter how the trigger event itself is latched --
    // this is a fundamentally different problem from the sword case, where B
    // starts from a real 0 every time. Fix: on a thrust trigger, force a
    // brief RELEASE window first (guaranteeing a real 0 sample reaches at
    // least one sim tick even if squeeze is held), THEN force a brief HOLD
    // window (guaranteeing a real 1 sample reaches at least one MORE sim
    // tick right after) -- a genuine, detectable 0->1->(back to whatever
    // squeeze wants) pulse, regardless of the left hand's current squeeze
    // state. kThrustForceReleaseSec (50ms) is comfortably longer than one
    // ~33ms 30Hz sim-tick period on its own, same reasoning as the sword
    // fix's 100ms hold; kThrustHoldSec (100ms) mirrors the sword fix
    // directly once the release window has done its job.
    constexpr double kThrustForceReleaseSec = 0.05;
    constexpr double kThrustHoldSec = 0.1;
    static double s_rightThrustForceReleaseRemaining = 0.0;
    static double s_rightThrustHoldRemaining = 0.0;
    if (screenMode) {
        s_rightThrustForceReleaseRemaining = 0.0;
        s_rightThrustHoldRemaining = 0.0;
    } else if (rightThrustEvent.triggered && !boomerangReady && !bottleOwnsGestures && !copyRodReady) {
        s_rightThrustForceReleaseRemaining = kThrustForceReleaseSec;
        s_rightThrustHoldRemaining = 0.0; // restart release phase even if previous pulse's hold was still running
    } else {
        const double dtSec = static_cast<double>(pacing.dt);
        if (s_rightThrustForceReleaseRemaining > 0.0) {
            s_rightThrustForceReleaseRemaining = std::max(0.0, s_rightThrustForceReleaseRemaining - dtSec);
            if (s_rightThrustForceReleaseRemaining <= 0.0) {
                s_rightThrustHoldRemaining = kThrustHoldSec;
            }
        } else if (s_rightThrustHoldRemaining > 0.0) {
            s_rightThrustHoldRemaining = std::max(0.0, s_rightThrustHoldRemaining - dtSec);
        }
    }
    const bool rightThrustForceRelease = !screenMode && s_rightThrustForceReleaseRemaining > 0.0;
    const bool rightThrustForceHold = !screenMode && s_rightThrustHoldRemaining > 0.0;

    // FISHING HOOKSET (2026-08-14) -- user report: "the fish bite and when
    // I pull they just let go." Traced the real minigame code first (see
    // vr_link::isFishingHookInWater()'s own comment, vr_link_visibility.hpp,
    // for the full reasoning): hook-setting reads dmg_rod_class's
    // rod_stick_y < -0.5f -- the MAIN/left stick pulled sharply back, not
    // the C-stick -- and VR's left thumbstick already correctly feeds that
    // value, so nothing was actually broken. The fix is a UX one: reuse the
    // SAME right-hand fast-motion detector already driving the shield-bash
    // thrust (g_rightThrust, above) to ALSO force a stick-down pulse while
    // the rod's hook is in the water, so a physical yank of the rod hand
    // sets the hook instead of requiring a thumbstick flick. Deliberately
    // NOT a second tuned SwingDetector instance -- overloading g_rightThrust
    // is harmless: forcing R while fishing does nothing (no shield
    // equipped), and this stick pulse does nothing unless the game's own
    // (untouched) mRemainingHookTime bite window is currently open.
    // A plain level-hold (no release-then-assert phase, unlike the R-button
    // fix above) is sufficient here -- rod_stick_y is read as a continuous
    // value every sim tick, not an edge, so just holding it low for a few
    // sim-tick periods guarantees at least one real read catches it.
    constexpr double kRodYankStickHoldSec = 0.15;
    static double s_rodYankStickHoldRemaining = 0.0;
    if (!screenMode && rightThrustEvent.triggered && dusk::vr::isFishingHookInWater()) {
        s_rodYankStickHoldRemaining = kRodYankStickHoldSec;
    } else {
        s_rodYankStickHoldRemaining =
            std::max(0.0, s_rodYankStickHoldRemaining - static_cast<double>(pacing.dt));
    }
    const bool rodYankForceStickDown = !screenMode && s_rodYankStickHoldRemaining > 0.0;

    // VIEW TOGGLE CHORD (2026-12-21, user request): hold left stick click +
    // right trigger for kViewToggleHoldSec to flip the "Third Person" VR
    // setting (game.vrThirdPerson) -- the same setting the VR menu toggles,
    // read live everywhere, and switching mid-game is already exercised by
    // "Third Person On Epona". Saved immediately so the choice persists.
    //
    // Left stick click is also Z (call Midna), so Z is held back for
    // kZHoldBackSec after each press: if the right trigger is down by then
    // (pressed first, together, or just after), the press belongs to the
    // chord and Z is suppressed until the stick click is released. Otherwise
    // Z goes through as normal -- held for as long as the click is (the game
    // reads held Z too, e.g. getHoldZ() in d_a_alink.cpp/d_camera.cpp), or
    // as a short pulse if the click was a quick tap released inside the
    // hold-back window. Cost: Midna is called ~0.2s later than before.
    constexpr float kViewToggleTriggerThreshold = 0.1f;  // same as kTriggerDeadzone below
    constexpr float kViewToggleHoldSec = 1.0f;
    constexpr float kZHoldBackSec = 0.2f;
    constexpr float kZTapPulseSec = 0.1f;
    static bool s_leftClickWasHeld = false;
    static bool s_leftClickClaimedByChord = false;
    static float s_leftClickHeldSec = 0.f;
    static float s_zTapPulseRemaining = 0.f;
    static float s_viewChordHeldSec = 0.f;
    static bool s_viewChordFired = false;
    const float viewToggleDt = static_cast<float>(pacing.dt);
    const bool viewToggleTriggerDown = rightTrigger > kViewToggleTriggerThreshold;
    bool zHeld = false;
    if (leftStickClickHeld) {
        if (!s_leftClickWasHeld) {
            s_leftClickHeldSec = 0.f;
            s_leftClickClaimedByChord = viewToggleTriggerDown;
        } else {
            s_leftClickHeldSec += viewToggleDt;
        }
        if (!s_leftClickClaimedByChord && viewToggleTriggerDown &&
            s_leftClickHeldSec < kZHoldBackSec) {
            s_leftClickClaimedByChord = true;
        }
        zHeld = !s_leftClickClaimedByChord && s_leftClickHeldSec >= kZHoldBackSec;
    } else if (s_leftClickWasHeld && !s_leftClickClaimedByChord &&
               s_leftClickHeldSec < kZHoldBackSec) {
        s_zTapPulseRemaining = kZTapPulseSec;  // quick tap: deliver it now
    }
    s_leftClickWasHeld = leftStickClickHeld;
    if (s_zTapPulseRemaining > 0.f) {
        zHeld = true;
        s_zTapPulseRemaining -= viewToggleDt;
    }

    const bool viewChordHeld =
        leftStickClickHeld && viewToggleTriggerDown && s_leftClickClaimedByChord;
    if (!viewChordHeld) {
        s_viewChordHeldSec = 0.f;
        s_viewChordFired = false;
    } else if (!s_viewChordFired) {
        s_viewChordHeldSec += viewToggleDt;
        if (s_viewChordHeldSec >= kViewToggleHoldSec) {
            s_viewChordFired = true;  // latched until the chord is released
            auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
            const bool canToggle = !screenMode && !menuVisible && link != nullptr &&
                                   !link->checkEventRun() && !dusk::vr::isRealCutsceneRunning();
            if (canToggle) {
                auto& thirdPerson = dusk::getSettings().game.vrThirdPerson;
                thirdPerson.setValue(!thirdPerson.getValue());
                dusk::config::save();
                duskVrLog(thirdPerson.getValue()
                              ? "[dusk::vr] view toggle chord: third person\n"
                              : "[dusk::vr] view toggle chord: first person\n");
            }
        }
    }

    PADStatus padStatus{};
    padStatus.err = PAD_ERR_NONE;
    if (rightAHeld) padStatus.button |= PAD_BUTTON_A;
    if (rightBHeld || leftSwingButtonHeld) padStatus.button |= PAD_BUTTON_B;
    if (leftXHeld) padStatus.button |= PAD_BUTTON_RIGHT;  // D-pad right (was D-pad left, was X)
    if (leftYHeld) padStatus.button |= PAD_BUTTON_UP;     // D-pad up (was Y)
    if (leftMenuHeld || rightStickClickHeld) padStatus.button |= PAD_BUTTON_START;
    // Z = left stick click, filtered by the view-toggle chord above.
    // On the gamepad layout Z is the right bumper instead.
    if ((zHeld && !gamepadLayout) || padExtras.rightBumper) padStatus.button |= PAD_TRIGGER_Z;
    if (padXHeld) padStatus.button |= PAD_BUTTON_X;
    if (padYHeld) padStatus.button |= PAD_BUTTON_Y;
    if (padExtras.dpadUp) padStatus.button |= PAD_BUTTON_UP;
    if (padExtras.dpadDown) padStatus.button |= PAD_BUTTON_DOWN;
    if (padExtras.dpadLeft) padStatus.button |= PAD_BUTTON_LEFT;
    if (padExtras.dpadRight) padStatus.button |= PAD_BUTTON_RIGHT;

    // Deadzones/thresholds matched to typical thumbstick/trigger/squeeze
    // noise floors -- avoids a resting controller reporting a tiny nonzero
    // value that would make wantsVirtualPad below think input is present
    // every frame.
    constexpr float kTriggerDeadzone = 0.1f;
    constexpr float kSqueezeThreshold = 0.5f;
    constexpr float kStickDeadzone = 0.15f;
    // While physically climbing the squeezes grab (vr_link::
    // updatePhysicalClimbState()) instead of pressing X / R.
    const bool squeezeClimbs = !screenMode && vr_link::isPhysicalClimbActive();
    // Physical grabbing: a hand touching or holding a grabbable object keeps
    // its grip for the grab (state from the last frame's update, which runs
    // later in tick()).
    const bool grabHoldsLeftSqueeze = !screenMode && vr_link::isPhysicalGrabSuppressingGrip(0);
    const bool grabHoldsRightSqueeze = !screenMode && vr_link::isPhysicalGrabSuppressingGrip(1);
    if (!gamepadLayout && rightSqueeze > kSqueezeThreshold && !squeezeClimbs && !sheathHoldsRightSqueeze &&
        !grabHoldsRightSqueeze) {
        padStatus.button |= PAD_BUTTON_X;  // was Z
    }
    if (!gamepadLayout && rightTrigger > kTriggerDeadzone) padStatus.button |= PAD_BUTTON_Y;   // was analog R
    const float lValue = std::max(gamepadLayout ? 0.f : leftTrigger, padLeftTrigger);
    if (lValue > kTriggerDeadzone) {
        padStatus.button |= PAD_TRIGGER_L;
        padStatus.triggerLeft = static_cast<u8>(std::clamp(lValue, 0.f, 1.f) * 255.f);
    }
    // R = raise shield (held, driven by left squeeze) OR a shield-bash
    // thrust pulse (see rightThrustForceRelease/Hold's own comment above for
    // why a plain OR isn't enough by itself -- the force-release phase can
    // override an existing squeeze-hold to guarantee spActionTrigger() sees
    // a real 0->1 edge).
    // On the gamepad layout R is the right trigger, which no gesture claims.
    const bool leftSqueezeIsR =
        !gamepadLayout && !squeezeClimbs && !sheathHoldsLeftSqueeze && !grabHoldsLeftSqueeze;
    const float rValue = std::max(leftSqueezeIsR ? leftSqueeze : 0.f, padRightTrigger);
    bool rWantsHeld = rValue > kTriggerDeadzone;
    if (rightThrustForceRelease) {
        rWantsHeld = false;
    } else if (rightThrustForceHold) {
        rWantsHeld = true;
    }
    if (rWantsHeld) {
        padStatus.button |= PAD_TRIGGER_R;  // analog R / raise shield -- was unbound
        const float rAnalog = rightThrustForceHold ? 1.0f : std::clamp(rValue, 0.f, 1.f);
        padStatus.triggerRight = static_cast<u8>(rAnalog * 255.f);
    }
    if (std::abs(leftStick.x) > kStickDeadzone || std::abs(leftStick.y) > kStickDeadzone) {
        padStatus.stickX = static_cast<s8>(std::clamp(leftStick.x, -1.f, 1.f) * 127.f);
        padStatus.stickY = static_cast<s8>(std::clamp(leftStick.y, -1.f, 1.f) * 127.f);
    }
    // Fishing hookset yank -- see rodYankForceStickDown's own comment above.
    // Overrides whatever the real left stick reported this frame (harmless:
    // only active for a brief pulse, only while the rod's hook is actually
    // in the water).
    if (rodYankForceStickDown) {
        padStatus.stickY = -127;
    }
    // Right thumbstick: UNBOUND from the C-stick/substick as of 2026-08-05
    // (see the mapping comment above) -- deliberately does NOT write
    // padStatus.substickX/Y anymore. Drives VR smooth-turn instead; see
    // updateSmoothTurn() below.
    //
    // EXCEPTION (2026-08-14) -- user report: the right-hand-yank hookset
    // gesture (rodYankForceStickDown, above) didn't fix "moving the rod
    // still unhooks the fish"; explicit follow-up request: "bind C stick
    // to the right stick, but only while you are fishing." While
    // isFishingRodActive() (vr_link_visibility.hpp) is true, the right
    // stick reverts to its ORIGINAL flatscreen role -- writes
    // padStatus.substickX/Y (same clamp/scale as the left stick's write
    // above) instead of driving smooth-turn, restoring real C-stick input
    // to d_a_mg_rod.cpp's cast-power/direction and rod-tip-steering logic
    // (rod_substick_x/y). Smooth-turn is deliberately SKIPPED (not just
    // fed zero) for these frames -- the physical stick is doing fishing
    // input instead, and the original flatscreen controls never used the
    // C-stick for camera turn while fishing either. The yank-gesture fix
    // from earlier this session is left in place, not reverted -- this is
    // an additional/alternative control, not a replacement.
    // Screen mode restores the right stick to the normal game-camera C-stick.
    //
    // 2026-11-14 (user request): while fishing only the right stick's Y goes
    // to the C-stick (cast pull-back/flick and the rod's pull-up checks, the
    // parts that matter in VR -- the tracked rod already steers the line);
    // its X turns like normal again. Whichever axis the stick is pushed
    // further along wins, so a cast flick doesn't also turn.
    const bool fishingRightStick = !screenMode && dusk::vr::isFishingRodActive();
    if (screenMode) {
        if (std::abs(rightStick.x) > kStickDeadzone || std::abs(rightStick.y) > kStickDeadzone) {
            padStatus.substickX = static_cast<s8>(std::clamp(rightStick.x, -1.f, 1.f) * 127.f);
            padStatus.substickY = static_cast<s8>(std::clamp(rightStick.y, -1.f, 1.f) * 127.f);
        }
    } else {
        float vrTurnStickX = rightStick.x;
        if (fishingRightStick) {
            const bool vertical = std::abs(rightStick.y) >= std::abs(rightStick.x);
            if (vertical && std::abs(rightStick.y) > kStickDeadzone) {
                padStatus.substickY = static_cast<s8>(std::clamp(rightStick.y, -1.f, 1.f) * 127.f);
            }
            if (vertical) vrTurnStickX = 0.f;
        }
        // Real physical gamepad's C-stick (2026-08-19, explicit user
        // request: "make the c stick function, c left and c right, rotate
        // the camera left and right in the same way that moving the right
        // stick rotates the hmd direction"). A player using a real gamepad
        // alongside VR motion controllers can already push its C-stick
        // left/right to orbit the flatscreen third-person camera --
        // mDoCPd_c::getSubStickX(PAD_1) below reads the exact same value
        // d_camera.cpp's own free-camera-control code reads, untouched by
        // this change -- but that orbit never reached the HEADSET's own
        // view rotation, only smooth-turn does: eyePoseToViewMtx's yawRad
        // parameter (vr_stereo_render.hpp) shows the VR eye's rotation
        // always comes from the real HMD pose plus smooth-turn's yaw
        // offset, never from d_camera.cpp's own camera orientation.
        // Feeding the real C-stick's X axis into the SAME
        // updateSmoothTurn() the VR right thumbstick already drives closes
        // that gap -- both inputs advance the same g_smoothTurnYawRad
        // accumulator, so they add rather than fight. Skipped while
        // fishing for the same reason the VR right stick is above: the
        // C-stick is already doing fishing input on those frames (real
        // hardware feeds d_a_mg_rod.cpp's rod_substick_x/y from this same
        // getSubStickX() call), so it shouldn't also spin the camera.
        //
        // 2026-09-21: both sources are summed into ONE turn axis before
        // the single update call below. For smooth turn this is identical
        // to the previous two separate calls (the update is linear in the
        // stick value); for snap turn it's required -- the edge detector
        // (g_snapTurnArmed) must see one combined signal, or a held
        // C-stick would keep the VR stick's snaps disarmed and vice versa.
        // A real gamepad's C-stick still only fishes while fishing.
        const float realCStickX = fishingRightStick ? 0.f : mDoCPd_c::getSubStickX(PAD_1);
        // No turning while the Dusklight menu is open: its right stick
        // scrolls the reading pane instead (scroll_reading_pane()). Still fed
        // through as zero so snap turn re-arms rather than firing on close.
        const float turnStickX =
            menuVisible ? 0.f : std::clamp(vrTurnStickX + realCStickX, -1.f, 1.f);
        const auto& turnSettings = dusk::getSettings().game;
        if (turnSettings.vrSnapTurn.getValue()) {
            dusk::vr::updateSnapTurn(turnStickX,
                static_cast<float>(turnSettings.vrSnapTurnAngle.getValue()));
        } else {
            dusk::vr::updateSmoothTurn(turnStickX, pacing.dt,
                static_cast<float>(turnSettings.vrSmoothTurnSpeed.getValue()));
        }
    }

    // "Flip With Iron Boots" (game.vrIronBootsCameraFlip): while the boots
    // hold Link to a magnetic surface, tilt the play space by his
    // mMagneBootMtx (his local -> world rotation; a pure tilt, no net yaw) so
    // the surface he stands on is the player's floor. Eased both ways so
    // attaching, letting go and the game's own snaps don't jerk the view.
    // Must run before anything below maps tracking space to the world
    // (head forward, aim, hands, eyes). See dusk::vr::g_playSpaceTilt.
    {
        constexpr float kPlaySpaceTiltEaseSec = 0.12f;
        auto* tiltLink = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
        dusk::vr::g_playSpaceTiltActive =
            dusk::getSettings().game.vrIronBootsCameraFlip.getValue() && tiltLink != nullptr &&
            vr_link::isFirstPerson(tiltLink) && tiltLink->checkMagneBootsOn();
        XrQuaternionf target{0.f, 0.f, 0.f, 1.f};
        if (dusk::vr::g_playSpaceTiltActive) {
            target = dusk::vr::quatFromRotMtx(tiltLink->getMagneBootsMtx());
        }
        const float t =
            1.f - std::exp(-static_cast<float>(pacing.dt) / kPlaySpaceTiltEaseSec);
        dusk::vr::g_playSpaceTilt = dusk::vr::slerpQuatXr(dusk::vr::g_playSpaceTilt, target, t);
        if (!dusk::vr::g_playSpaceTiltActive && dusk::vr::g_playSpaceTilt.w > 0.99999f) {
            dusk::vr::g_playSpaceTilt = XrQuaternionf{0.f, 0.f, 0.f, 1.f};
        }
    }

    // Scripted-camera facing assist (2026-08-19 request, Third Person VR
    // setting only). Two independent mechanisms, split same day per an
    // explicit follow-up request to treat Z-targeting differently from
    // cutscenes -- see each block's own comment for why. Both deliberately
    // scoped to Third Person mode only (plain first-person VR already
    // anchors the camera to Link's own head/core, where this wouldn't make
    // sense) and computed BEFORE the g_headMoveAngleS block right below, so
    // movement direction stays in sync with whatever yaw either one
    // converges to this same frame rather than reading a one-frame-stale
    // value.

    // --- Third Person: turn with the game camera ---
    //
    // "game.vrThirdPersonFollowCameraYaw" (default on). Each frame, the
    // flatscreen camera's own yaw CHANGE since last frame is added to the
    // smooth-turn yaw -- a relative nudge, never an absolute lock, so the
    // headset still looks anywhere on top of it. Runs BEFORE the cutscene/
    // Z-target blocks below: those snap to an absolute direction, so on a
    // frame where they fire they simply override this. A single-frame change
    // larger than the jump-cut threshold is treated as a cut/warp (room load,
    // camera reset) and ignored rather than spun through. Cutscenes are left
    // to the jump-cut block. C-stick orbit input never reaches the game
    // camera in VR (dCamera_c::updatePad()), so every delta here is the
    // camera's own follow/scripted movement, not the player's stick.
    if (!screenMode) {
    {
        static bool s_followWasActive = false;
        static s16 s_followLastCamYawS = 0;

        // Count down the head-driven-aim window (see noteHeadDrivenAim()).
        if (g_headDrivenAimRemainingSec > 0.f) {
            g_headDrivenAimRemainingSec -= static_cast<float>(pacing.dt);
        }

        bool followActive = false;
        if (dusk::getSettings().game.vrThirdPersonFollowCameraYaw.getValue() &&
            !dusk::vr::isRealCutsceneRunning() && !dusk::vr::isHeadDrivenAimActive())
        {
            auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
            if (link && vr_link::isVrThirdPersonActive(link)) {
                followActive = !dusk::vr::isVrFirstPerson(link);
            }
        }

        bool haveYaw = false;
        s16 camYawS = 0;
        if (followActive) {
            if (view_class* view = dComIfGd_getView()) {
                const float dx = view->lookat.center.x - view->lookat.eye.x;
                const float dz = view->lookat.center.z - view->lookat.eye.z;
                if (std::abs(dx) > 0.0001f || std::abs(dz) > 0.0001f) {
                    camYawS = cM_atan2s(dx, dz);
                    haveYaw = true;
                }
            }
        }

        if (haveYaw) {
            if (s_followWasActive) {
                const s16 deltaS = static_cast<s16>(camYawS - s_followLastCamYawS);
                const float deltaRad = cM_s2rad(deltaS);
                if (std::abs(deltaRad) <
                    cM_s2rad(cM_deg2s(dusk::vr::kScriptedCameraJumpCutThresholdDeg)))
                {
                    dusk::vr::snapScriptedCameraYaw(deltaRad);
                }
            }
            s_followLastCamYawS = camYawS;
        }
        s_followWasActive = haveYaw;
    }

    // --- Turn with Epona ---
    //
    // "game.vrTurnWithEpona" (default on). While riding, Epona's yaw change
    // is added to the smooth-turn yaw, so the view turns with her. Her
    // shape_angle only changes once per sim tick, so a smoothed yaw eases
    // toward it and only the smoothed step is applied (same approach as the
    // first-person Z-target focus). A single-tick change past the jump-cut
    // threshold (warp, reset) re-bases instead of spinning. Skipped during
    // events and when Third Person's "Turn With Game Camera" is already
    // turning the view (the game camera follows Epona, so both would add
    // the same turn).
    {
        static bool s_eponaWasActive = false;
        static s16 s_eponaLastYawS = 0;
        static float s_eponaSmoothedYawRad = 0.f;

        const daHorse_c* horse = nullptr;
        if (dusk::getSettings().game.vrTurnWithEpona.getValue()) {
            if (auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer())) {
                const bool cameraFollowTurns =
                    dusk::getSettings().game.vrThirdPersonFollowCameraYaw.getValue() &&
                    !dusk::vr::isVrFirstPerson(link);
                if (link->checkReinRide() && !link->checkEventRun() && !cameraFollowTurns) {
                    horse = dComIfGp_getHorseActor();
                }
            }
        }

        if (horse != nullptr) {
            constexpr float kPi = 3.14159265358979323846f;
            const s16 yawS = horse->shape_angle.y;
            const s16 tickDeltaS = static_cast<s16>(yawS - s_eponaLastYawS);
            if (!s_eponaWasActive ||
                std::abs(cM_s2rad(tickDeltaS)) >=
                    cM_s2rad(cM_deg2s(dusk::vr::kScriptedCameraJumpCutThresholdDeg)))
            {
                s_eponaSmoothedYawRad = cM_s2rad(yawS);
            } else {
                constexpr float kEponaTurnSmoothingSec = 0.1f;
                float gap = cM_s2rad(yawS) - s_eponaSmoothedYawRad;
                while (gap > kPi) gap -= 2.f * kPi;
                while (gap < -kPi) gap += 2.f * kPi;
                const float alpha = 1.f - std::exp(-pacing.dt / kEponaTurnSmoothingSec);
                const float step = gap * alpha;
                s_eponaSmoothedYawRad += step;
                dusk::vr::snapScriptedCameraYaw(step);
            }
            s_eponaLastYawS = yawS;
        }
        s_eponaWasActive = horse != nullptr;
    }

    // --- Spin with spin attack ---
    //
    // "game.vrSpinAttackCameraSpin" (default on, first person only). The
    // spin attack's 360 is in the animation itself -- shape_angle never
    // changes -- so the view is turned a full 360 driven by the animation
    // frame: eased across the attack window (the same frames the game uses
    // for the hitbox), right turns clockwise like smooth-turning right.
    // Frame-driven rather than read from Link's joints: the turn is always
    // exactly 360 (no leftover offset), and Full Body IK rewriting the body
    // can't feed back into it. The anim frame only advances per sim tick, so
    // the applied turn eases toward the target per real frame. If the spin
    // ends early (cancel, damage), the turn still finishes, so the view
    // always ends facing where it started.
    {
        constexpr float kTwoPi = 2.f * 3.14159265358979323846f;
        constexpr float kSpinSmoothingSec = 0.04f;
        static bool s_spinActive = false;  // a turn is in progress
        static float s_spinTargetRad = 0.f;
        static float s_spinAppliedRad = 0.f;
        static float s_spinLastFrame = 0.f;
        static float s_spinDir = 0.f;  // -1 right (clockwise), +1 left

        bool inSpin = false;
        float frame = 0.f;
        float spinStart = 0.f;
        float spinEnd = 0.f;
        float dir = 0.f;
        auto* spinLink = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
        if (dusk::getSettings().game.vrSpinAttackCameraSpin.getValue() && spinLink != nullptr &&
            spinLink->mProcID == daAlink_c::PROC_CUT_TURN && dusk::vr::isVrFirstPerson(spinLink))
        {
            const auto& cutTurn = spinLink->mpHIO->mCut.mCutTurn.m;
            const bool right = spinLink->mProcVar4.field_0x3010 == 1;
            spinStart = right ? cutTurn.mRightAttackStartFrame : cutTurn.mLeftAttackStartFrame;
            spinEnd = right ? cutTurn.mRightAttackEndFrame : cutTurn.mLeftAttackEndFrame;
            dir = right ? -1.f : 1.f;
            frame = spinLink->mUnderFrameCtrl[0].getFrame();
            inSpin = spinEnd > spinStart;
        }

        if (inSpin) {
            // A new spin (fresh entry, or a re-entry that restarted the
            // animation): finish any turn still in progress first.
            const bool restarted = s_spinActive && (frame < s_spinLastFrame || dir != s_spinDir);
            if (restarted) {
                dusk::vr::snapScriptedCameraYaw(s_spinTargetRad - s_spinAppliedRad);
            }
            if (!s_spinActive || restarted) {
                s_spinActive = true;
                s_spinAppliedRad = 0.f;
                s_spinDir = dir;
            }
            float t = std::clamp((frame - spinStart) / (spinEnd - spinStart), 0.f, 1.f);
            t = t * t * (3.f - 2.f * t);  // smoothstep
            s_spinTargetRad = s_spinDir * kTwoPi * t;
            s_spinLastFrame = frame;
        } else if (s_spinActive) {
            s_spinTargetRad = s_spinDir * kTwoPi;  // left the spin: finish the turn
        }

        if (s_spinActive) {
            const float gap = s_spinTargetRad - s_spinAppliedRad;
            const float alpha =
                1.f - std::exp(-static_cast<float>(pacing.dt) / kSpinSmoothingSec);
            const bool closing = std::abs(gap) < 0.002f;
            const float step = closing ? gap : gap * alpha;
            s_spinAppliedRad = closing ? s_spinTargetRad : s_spinAppliedRad + step;
            dusk::vr::snapScriptedCameraYaw(step);
            if (!inSpin && closing) {
                s_spinActive = false;
            }
        }
    }

    // --- Cutscenes: jump-cut detection only ---
    //
    // REDESIGNED 2026-08-19 after two rejected continuous-pull attempts --
    // see snapScriptedCameraYaw()'s own comment (vr_smooth_turn.hpp) for
    // that history. Detects a JUMP CUT -- the flatscreen camera's own
    // facing direction changing by a large amount within a single frame
    // (a cutscene shot change) -- and instantly snaps g_smoothTurnYawRad to
    // match only then; the rest of the time (including during a real
    // cutscene between cuts), free-look is completely untouched.
    //
    // Z-targeting used to share this same jump-cut path (its initial
    // engage snap is itself a jump), but was split out into its own block
    // below per explicit follow-up request: unlike a cutscene, the Z-target
    // camera's swing INTO its resting position behind Link is a smooth,
    // continuous transition (never a single-frame jump), so jump-cut
    // detection alone never tracked that swing -- only the very first
    // instant of it.
    {
        // Persists across frames/activations -- deliberately NOT reset on
        // a false->true transition, since the "just activated" branch below
        // never reads it (only writes it fresh for the next frame's
        // comparison), and the "still active" branch's very first read
        // after a fresh activation is guarded by that same branch split.
        static s16 s_cutsceneJumpCutLastTargetYawS = 0;
        static bool s_cutsceneJumpCutWasActive = false;

        // Gated on the ACTUAL current first/third-person state
        // (isVrFirstPerson()), not the raw "Third Person" setting value
        // alone -- as of 2026-08-20, a real cutscene can go third-person
        // two different ways: the global Third Person setting (what this
        // used to check exclusively), OR the newer per-cutscene default
        // (isFirstPerson() returns false for real cutscenes unless the
        // EXPERIMENTAL "Cutscenes First-Person" toggle is on -- see
        // isFirstPerson()'s own comment, vr_link_visibility.hpp). Checking
        // the raw setting alone meant this facing-assist silently stopped
        // firing for ordinary (non-Third-Person-mode) cutscenes once they
        // started defaulting to third-person via that second path --
        // exactly the "camera no longer recenters" regression report this
        // fixes. Correctly still skips when the EXPERIMENTAL toggle makes
        // a cutscene first-person instead (isVrFirstPerson() true there),
        // matching this whole mechanism's original "plain first-person VR
        // is completely untouched" design intent.
        // EXTENDED 2026-09-29 (game.vrCutsceneFaceCamera, default on): covers
        // every event where the view follows the game's camera (third-person
        // fallback during any event -- real cutscenes, and e.g. events where
        // Link isn't drawn), not just isRealCutsceneRunning(); and on the
        // way back out, snaps to Link's facing so gameplay resumes looking
        // where he faces. The setting off disables all of this block.
        const bool faceCutsceneCamera = dusk::getSettings().game.vrCutsceneFaceCamera.getValue();
        auto* cutsceneLink = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
        bool cutsceneActive = false;
        if (faceCutsceneCamera && cutsceneLink != nullptr) {
            const bool eventCamera = cutsceneLink->checkEventRun() &&
                                     !dusk::vr::isVrFirstPerson(cutsceneLink) &&
                                     !dusk::vr::isWolfFirstPersonView(cutsceneLink);
            cutsceneActive = eventCamera ||
                             (dusk::vr::isRealCutsceneRunning() &&
                              !dusk::vr::isVrFirstPerson(cutsceneLink));
        }

        if (!cutsceneActive && s_cutsceneJumpCutWasActive && faceCutsceneCamera &&
            cutsceneLink != nullptr)
        {
            // Event just ended: face the way Link faces.
            const cXyz currentHeadForward = vr_render::computeHeadWorldForward(
                hmdPose, dusk::vr::getSmoothTurnYawRad());
            const s16 currentYawS = cM_atan2s(currentHeadForward.x, currentHeadForward.z);
            dusk::vr::snapScriptedCameraYaw(
                cM_s2rad(static_cast<s16>(cutsceneLink->shape_angle.y - currentYawS)));
        }

        if (cutsceneActive) {
            if (view_class* view = dComIfGd_getView()) {
                const float dx = view->lookat.center.x - view->lookat.eye.x;
                const float dz = view->lookat.center.z - view->lookat.eye.z;
                // Skip a degenerate/zero-length lookat direction (e.g. a
                // stray frame where eye and center coincide) rather than
                // feeding cM_atan2s(0, 0) an undefined angle.
                if (std::abs(dx) > 0.0001f || std::abs(dz) > 0.0001f) {
                    const s16 targetYawS = cM_atan2s(dx, dz);

                    // s16 subtraction wraps to the shortest signed angular
                    // gap automatically (standard BAMS convention, same
                    // trick this engine's own angle-delta code relies on
                    // elsewhere).
                    const bool isCut = !s_cutsceneJumpCutWasActive ||
                        std::abs(cM_s2rad(static_cast<s16>(
                            targetYawS - s_cutsceneJumpCutLastTargetYawS))) >=
                            cM_s2rad(cM_deg2s(dusk::vr::kScriptedCameraJumpCutThresholdDeg));

                    if (isCut) {
                        const cXyz currentHeadForward = vr_render::computeHeadWorldForward(
                            hmdPose, dusk::vr::getSmoothTurnYawRad());
                        const s16 currentYawS =
                            cM_atan2s(currentHeadForward.x, currentHeadForward.z);
                        const s16 gapS = static_cast<s16>(targetYawS - currentYawS);
                        dusk::vr::snapScriptedCameraYaw(cM_s2rad(gapS));
                    }

                    s_cutsceneJumpCutLastTargetYawS = targetYawS;
                }
            }
        }

        s_cutsceneJumpCutWasActive = cutsceneActive;
    }

    // --- Z-targeting: track the swing-in, then release to free-look ---
    //
    // Explicit follow-up request: "z targeting always makes the camera face
    // the right way, until it is centered behind link. Once it is behind
    // Link you should be able to look around, even while targeting. But
    // the initial camera movement should face him." Unlike the cutscene
    // block above, this fully snaps g_smoothTurnYawRad to match the
    // flatscreen Z-target camera EVERY FRAME while that camera is still
    // visibly swinging into position -- not just once. This is safe/
    // correct specifically because the source being copied (the flatscreen
    // camera's own already-smooth swing-in animation) is itself smooth, so
    // mirroring it frame-by-frame reads as smooth tracking rather than the
    // earlier rejected continuous-pull design's jitter/fight (that design's
    // problem was fighting the PLAYER's own head input every frame, not
    // tracking a smooth source -- this only ever runs during the brief,
    // one-time swing-in, not for the whole duration of the hold).
    //
    // "Settled" (swing-in finished, hand control back to the player) is
    // detected via TWO independent signals, same "real settle + a bounded
    // fallback" shape this codebase already uses for the core-anchor
    // calibration (vr_link_visibility.hpp's computeRawCoreAnchoredEye()):
    // several consecutive frames where the camera's own per-frame movement
    // has dropped below a small threshold (it's actually stopped moving),
    // OR a generous max duration elapses regardless (so ongoing camera
    // micro-adjustments from the player continuing to move while locked on
    // -- a normal, expected thing, not part of the initial swing -- can't
    // indefinitely withhold free-look). Once settled, this state machine
    // does nothing for the REST of that Z-target hold, even if the
    // flatscreen camera keeps adjusting afterward (e.g. circling the
    // target) -- exactly the "once it is behind Link... even while
    // targeting" free-look guarantee that was asked for. Releasing and
    // re-engaging Z-target resets back to the tracking phase.
    {
        enum class ZTargetTrack : u8 { Idle, Tracking, Settled };
        static ZTargetTrack s_zTargetTrackState = ZTargetTrack::Idle;
        static s16 s_zTargetLastTargetYawS = 0;
        static int s_zTargetSettleStreak = 0;
        static float s_zTargetTrackElapsedSec = 0.f;

        // First-person Z-target focus (game.vrZTargetCameraFocus): there's no
        // flatscreen camera to follow in first person, so aim at the target
        // itself. On lock-on (or switching targets) snap the view to the
        // target's bearing from Link; after that, add only the CHANGE in that
        // bearing each frame -- a relative nudge like "Turn With Game Camera",
        // so the target stays where it was in view as it or Link moves while
        // the headset still looks anywhere freely (never fights head input).
        {
            static fopAc_ac_c* s_fpFocusTarget = nullptr;
            static s16 s_fpFocusLastBearingS = 0;
            static float s_fpFocusSmoothedBearingRad = 0.f;

            fopAc_ac_c* target = nullptr;
            daAlink_c* fpLink = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
            if (dusk::getSettings().game.vrZTargetCameraFocus.getValue() && fpLink != nullptr &&
                !fpLink->checkEventRun() && dusk::vr::isVrFirstPerson(fpLink))
            {
                target = fpLink->getAttentionLockTarget();
            }

            if (target == nullptr) {
                s_fpFocusTarget = nullptr;
            } else {
                const float dx = target->current.pos.x - fpLink->current.pos.x;
                const float dz = target->current.pos.z - fpLink->current.pos.z;
                // Too close to have a stable bearing (target right on top of
                // Link): hold, don't swing wildly.
                constexpr float kMinFocusDistUnits = 40.f;
                if (dx * dx + dz * dz > kMinFocusDistUnits * kMinFocusDistUnits) {
                    const s16 bearingS = cM_atan2s(dx, dz);
                    const bool jump = std::abs(cM_s2rad(static_cast<s16>(
                                          bearingS - s_fpFocusLastBearingS))) >=
                                      cM_s2rad(cM_deg2s(dusk::vr::kScriptedCameraJumpCutThresholdDeg));
                    if (target != s_fpFocusTarget || jump) {
                        // New lock-on / new target / bearing jump: center it.
                        const cXyz currentHeadForward = vr_render::computeHeadWorldForward(
                            hmdPose, dusk::vr::getSmoothTurnYawRad());
                        const s16 currentYawS =
                            cM_atan2s(currentHeadForward.x, currentHeadForward.z);
                        dusk::vr::snapScriptedCameraYaw(
                            cM_s2rad(static_cast<s16>(bearingS - currentYawS)));
                        s_fpFocusSmoothedBearingRad = cM_s2rad(bearingS);
                    } else {
                        // Both positions only change once per 30Hz sim tick
                        // (and enemies sway with their animations), so the
                        // raw bearing moves in steps. Ease a smoothed bearing
                        // toward it (framerate-independent exponential
                        // smoothing) and apply only the smoothed change.
                        constexpr float kFocusSmoothingTimeConstantSec = 0.2f;
                        constexpr float kPi = 3.14159265358979323846f;
                        float gap = cM_s2rad(bearingS) - s_fpFocusSmoothedBearingRad;
                        while (gap > kPi) gap -= 2.f * kPi;
                        while (gap < -kPi) gap += 2.f * kPi;
                        const float alpha =
                            1.f - std::exp(-pacing.dt / kFocusSmoothingTimeConstantSec);
                        const float step = gap * alpha;
                        s_fpFocusSmoothedBearingRad += step;
                        dusk::vr::snapScriptedCameraYaw(step);
                    }
                    s_fpFocusTarget = target;
                    s_fpFocusLastBearingS = bearingS;
                }
            }
        }

        bool zTargetActive = false;
        if (dusk::getSettings().game.vrZTargetCameraFocus.getValue()) {
            auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
            if (link && vr_link::isVrThirdPersonActive(link)) {
                zTargetActive = link->checkAttentionLock();
            }
        }

        if (!zTargetActive) {
            s_zTargetTrackState = ZTargetTrack::Idle;
            s_zTargetSettleStreak = 0;
            s_zTargetTrackElapsedSec = 0.f;
        } else if (view_class* view = dComIfGd_getView()) {
            const float dx = view->lookat.center.x - view->lookat.eye.x;
            const float dz = view->lookat.center.z - view->lookat.eye.z;
            if (std::abs(dx) > 0.0001f || std::abs(dz) > 0.0001f) {
                const s16 targetYawS = cM_atan2s(dx, dz);

                if (s_zTargetTrackState == ZTargetTrack::Idle) {
                    // Just engaged this frame -- start tracking and snap
                    // immediately (no valid "last frame" delta to compare
                    // against yet, and the player's view was very likely
                    // facing nothing like the target direction the moment
                    // before this).
                    s_zTargetTrackState = ZTargetTrack::Tracking;
                    s_zTargetSettleStreak = 0;
                    s_zTargetTrackElapsedSec = 0.f;
                    const cXyz currentHeadForward = vr_render::computeHeadWorldForward(
                        hmdPose, dusk::vr::getSmoothTurnYawRad());
                    const s16 currentYawS =
                        cM_atan2s(currentHeadForward.x, currentHeadForward.z);
                    dusk::vr::snapScriptedCameraYaw(
                        cM_s2rad(static_cast<s16>(targetYawS - currentYawS)));
                } else if (s_zTargetTrackState == ZTargetTrack::Tracking) {
                    s_zTargetTrackElapsedSec += pacing.dt;

                    const float deltaDeg = std::abs(cM_s2rad(static_cast<s16>(
                        targetYawS - s_zTargetLastTargetYawS))) * (180.f / 3.14159265358979323846f);
                    if (deltaDeg < dusk::vr::kZTargetCameraSettleThresholdDeg) {
                        ++s_zTargetSettleStreak;
                    } else {
                        s_zTargetSettleStreak = 0;
                    }

                    const bool settled =
                        s_zTargetSettleStreak >= dusk::vr::kZTargetCameraSettleRequiredConsecutiveFrames ||
                        s_zTargetTrackElapsedSec >= dusk::vr::kZTargetCameraTrackMaxDurationSec;

                    if (settled) {
                        s_zTargetTrackState = ZTargetTrack::Settled;
                    } else {
                        const cXyz currentHeadForward = vr_render::computeHeadWorldForward(
                            hmdPose, dusk::vr::getSmoothTurnYawRad());
                        const s16 currentYawS =
                            cM_atan2s(currentHeadForward.x, currentHeadForward.z);
                        dusk::vr::snapScriptedCameraYaw(
                            cM_s2rad(static_cast<s16>(targetYawS - currentYawS)));
                    }
                }
                // ZTargetTrack::Settled -- do nothing; full free-look for
                // the rest of this Z-target hold.

                s_zTargetLastTargetYawS = targetYawS;
            }
        }
    }
    }

    // See g_headMoveAngleS's declaration comment for the bug this fixes.
    // Computed here (once per frame, not per eye) rather than lazily in
    // getHeadMoveAngleS() itself, matching this file's existing pattern for
    // per-frame-cached values (g_smoothTurnYawRad above) -- hmdPose is
    // already available (located earlier in tick()) and the smooth-turn
    // yaw offset was just updated on the line above, so both inputs this
    // needs are fresh for this frame.
    {
        const cXyz headForward =
            vr_render::computeHeadWorldForward(hmdPose, dusk::vr::getSmoothTurnYawRad());
        g_headMoveAngleS = cM_atan2s(headForward.x, headForward.z);
        g_headWorldForward = headForward;

        // HMD-based aim pitch (see getHeadAimAngles()'s own comment,
        // vr_main.hpp) -- same horizontal-length/atan2s(y, horiz) shape and
        // same negation as g_controllerAimPitchS below, on the theory that
        // the sign requirement comes from mBodyAngle.x's own convention
        // (what both pitches ultimately feed, d_a_alink_link.inc), not from
        // which vector produced the y-component. Untested assumption --
        // flip the sign here first if head-based aim pitch reads inverted
        // in-headset, same "guess, test, flip if backwards" caveat every
        // other rotation-sign guess in this project has needed at least
        // once before landing.
        const float horiz = std::sqrt(headForward.x * headForward.x + headForward.z * headForward.z);
        g_headAimPitchS = static_cast<s16>(-cM_atan2s(headForward.y, horiz));
    }

    // Right-controller-pointing aim direction -- see g_controllerAimYawS/
    // g_controllerAimPitchS's own declaration comment. yaw/pitch formulas
    // match g_headMoveAngleS's own cM_atan2s(x, z) / cM_atan2s(y,
    // horizontalLength) conventions just above (already proven correct
    // there for the HMD's own forward direction).
    //
    // REJECTED, first attempt: sourced this from buildHandMtx()'s grip-based
    // mesh-forward calibration. Real in-headset test found yaw off by a
    // FIXED 90 degrees AND -- the more important finding -- physically
    // yawing the controller made pitch/roll appear to swap, direct evidence
    // of a wrong SOURCE vector, not just a wrong constant. A follow-up
    // angle-space patch (subtract 90 degrees from yaw, negate pitch) was
    // reverted without even testing it -- per this project's own hard-won
    // "don't attempt a column swap to fix an axis-confusion symptom --
    // provably cannot work" lesson (CLAUDE.md section 12's algebraic proof),
    // a uniform correction (matrix column swap OR constant angle offset)
    // cannot change which physical rotation axis feeds which computed
    // output, only the resting orientation -- so patching the angle output
    // further was never going to fix an axis-confusion symptom. See
    // vr_link::computeControllerAimForward()'s own comment
    // (vr_link_visibility.hpp) for the full writeup and the current
    // approach (OpenXR's own aim pose, rightAimPose, instead of the grip
    // pose + mesh calibration).
    //
    // CONFIRMED in-headset (round 2): the aim-pose switch fixed the
    // axis-confusion symptom entirely -- yaw and pitch now respond only to
    // their own physical motion, no bleed-through -- leaving just a plain
    // inverted pitch. Unlike round 1's rejected pitch negation (which was
    // discarded alongside a wrong SOURCE vector, so it was never actually
    // safe to trust in isolation), this negation is now applied on top of
    // a confirmed-correctly-separated source, which is exactly the class
    // of fix a plain sign flip IS capable of (see the "column swap" lesson
    // above -- it only ever objected to using a uniform correction to fix
    // axis MIXING, not to a sign flip on an already axis-clean value).
    {
        const vr_link::Vec3f aimForward =
            vr_link::computeControllerAimForward(rightAimPose, dusk::vr::getSmoothTurnYawRad());
        const float horiz = std::sqrt(aimForward.x * aimForward.x + aimForward.z * aimForward.z);
        g_rightAimForward = aimForward;
        g_controllerAimYawS = cM_atan2s(aimForward.x, aimForward.z);
        g_controllerAimPitchS = static_cast<s16>(-cM_atan2s(aimForward.y, horiz));

        const vr_link::Vec3f leftAimForward =
            vr_link::computeControllerAimForward(leftAimPose, dusk::vr::getSmoothTurnYawRad());
        const float leftHoriz =
            std::sqrt(leftAimForward.x * leftAimForward.x + leftAimForward.z * leftAimForward.z);
        g_leftAimForward = leftAimForward;
        g_controllerAimLeftYawS = cM_atan2s(leftAimForward.x, leftAimForward.z);
        g_controllerAimLeftPitchS = static_cast<s16>(-cM_atan2s(leftAimForward.y, leftHoriz));
    }

    constexpr u32 kVrPadPort = PAD_CHAN0;
    // substickX/Y checks re-added 2026-08-14 -- section 15 dropped them as
    // "always zero" when the C-stick was fully unbound from padStatus; the
    // fishing-only C-stick rebind above (isFishingRodActive()) can now
    // write real nonzero values here again, and those need to reach
    // PADSetVirtualStatus() even when every other field is zero (e.g. pure
    // C-stick casting input with the rest of the controller idle).
    const bool wantsVirtualPad = padStatus.button != 0 || padStatus.stickX != 0 ||
                                  padStatus.stickY != 0 || padStatus.triggerLeft != 0 ||
                                  padStatus.triggerRight != 0 || padStatus.substickX != 0 ||
                                  padStatus.substickY != 0;
    if (wantsVirtualPad) {
        PADSetVirtualStatus(kVrPadPort, &padStatus);
    } else {
        PADClearVirtualStatus(kVrPadPort);
    }

    // Game rumble (port 0 motor, toggled per game frame by rumble patterns)
    // -> both Touch controllers. Each pulse lasts about one refresh and is
    // renewed while the motor stays on, so pattern gaps still read as gaps.
    {
        static bool s_hapticOn = false;
        const bool on = JUTGamePad::CRumble::mStatus[kVrPadPort] != 0;
        if (on || s_hapticOn) {
            for (const XrPath hand : {g_leftHandPath, g_rightHandPath}) {
                XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
                info.action = g_hapticAction;
                info.subactionPath = hand;
                if (on) {
                    XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
                    vib.duration = 25'000'000;  // ns
                    vib.frequency = XR_FREQUENCY_UNSPECIFIED;
                    vib.amplitude = 0.6f;
                    xrApplyHapticFeedback(g_session->session(), &info,
                                          reinterpret_cast<const XrHapticBaseHeader*>(&vib));
                } else {
                    xrStopHapticFeedback(g_session->session(), &info);
                }
            }
        }
        s_hapticOn = on;
    }

    // --- Link head hide + hand matrix mapping ---
    vr_link::FrameInput frameInput{hmdPose, rightPose, leftPose, rightAimPose, leftAimPose,
                                    dusk::vr::getSmoothTurnYawRad()};
    vr_link::updateFrame(frameInput);

    // ACTUAL FIX for section 20's persistent hand-lag bug (2026-08-09) --
    // must run AFTER updateFrame() above (computes this frame's tracked
    // matrices into vr_link::detail::s_rightHandMtx/s_leftHandMtx) and
    // BEFORE the per-eye loop below opens either eye's real draw. See
    // refreshTrackedHandDrawMtxLive()'s own comment (vr_link_visibility.hpp)
    // for the full root-cause writeup: applyTrackedHandMtx()'s existing
    // per-eye call site (d_a_alink.cpp, inside daAlink_c::draw()) was
    // proven, via a full-session [dusk::vr::eyepasscheck] log capture, to
    // never actually run during a real VR eye pass -- this call site does.
    // Not while Link's models are being swapped (2026-10-18 crash: J3DModel::
    // calc() on the wooden sword from refreshTrackedItemMtxLive(), while
    // transforming to Wolf Link in rando). A transform or clothes change frees
    // the current form's archive (mpArcHeap->freeAll(), loadModelDVD()) and
    // loads the new one over several frames while mClothesChangeWaitTimer
    // counts; models built from that archive (wooden sword, lantern, boots,
    // body) point at freed data until changeWolf()/changeLink() rebuilds them,
    // and Link is still flagged human, so isFirstPerson() doesn't exclude it.
    // The game itself leaves those models alone while the timer runs.
    const auto* refreshLink = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
    const bool linkModelsSwapping = refreshLink != nullptr && refreshLink->getClothesChangeWaitTimer() != 0;
    if (!screenMode && !linkModelsSwapping) {
    // Physical bow: nock/pull from the real controllers, then lock the draw
    // hand to the arrow and pose the bow string -- before anything below
    // poses the hands/arms or calcs the bow.
    vr_link::updatePhysicalBowState(g_rightAimForward, g_leftAimForward, pacing.dt);
    vr_link::updatePhysicalSlingshotState(g_leftAimForward, pacing.dt);
    // Physical climbing: grab/pull from the squeezes, gripped hand held on
    // its grab point.
    vr_link::updatePhysicalClimbState(leftSqueeze, rightSqueeze);
    // Physical grabbing: touch + grip picks up carryable objects; the held
    // object's pose (and, two-handed, the drawn hands) come from here.
    {
        const bool sheathOwns[2] = {sheathHoldsLeftSqueeze, sheathHoldsRightSqueeze};
        vr_link::updatePhysicalGrabState(leftPose, rightPose, dusk::vr::getSmoothTurnYawRad(),
                                         leftSqueeze, rightSqueeze, sheathOwns,
                                         static_cast<float>(pacing.dt));
    }
    for (int grabHand = 0; grabHand < 2; ++grabHand) {
        const int grabEvent = vr_link::consumePhysicalGrabHapticEvent(grabHand);
        if (grabEvent == 0) continue;
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = g_hapticAction;
        info.subactionPath = grabHand == 0 ? g_leftHandPath : g_rightHandPath;
        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
        // Same feel as Physical Sheathing: light tap on touch, stronger on grab.
        vib.duration = grabEvent == 2 ? 40'000'000 : 15'000'000;  // ns
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = grabEvent == 2 ? 0.6f : 0.25f;
        xrApplyHapticFeedback(g_session->session(), &info,
                              reinterpret_cast<const XrHapticBaseHeader*>(&vib));
    }
    // Physical swimming: arm strokes -> push (vr_link_visibility.hpp).
    vr_link::updatePhysicalSwimState(pacing.dt);
    // Physical sheathing: a light tap when the sword hand reaches the hilt, a
    // stronger one when it draws or puts the sword away.
    if (const int sheathEvent = vr_link::consumeSheathHapticEvent(); sheathEvent != 0) {
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = g_hapticAction;
        info.subactionPath = swapSwordShieldHands ? g_rightHandPath : g_leftHandPath;
        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
        vib.duration = sheathEvent == 2 ? 40'000'000 : 15'000'000;  // ns
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = sheathEvent == 2 ? 0.6f : 0.25f;
        xrApplyHapticFeedback(g_session->session(), &info,
                              reinterpret_cast<const XrHapticBaseHeader*>(&vib));
    }
    if (const int grabHand = vr_link::consumeClimbGrabEvent(); grabHand >= 0) {
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = g_hapticAction;
        info.subactionPath = grabHand == 0 ? g_leftHandPath : g_rightHandPath;
        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
        vib.duration = 25'000'000;  // ns
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = 0.4f;
        xrApplyHapticFeedback(g_session->session(), &info,
                              reinterpret_cast<const XrHapticBaseHeader*>(&vib));
    }
    if (auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer())) {
        dusk::vr::refreshTrackedHandDrawMtxLive(link->getHandModel());
    }

    // Particles/emitters re-placed live this frame (boot magnet zap, sword
    // charge glow, lantern flame) are marked by the refreshes below; clear
    // last frame's marks once, before any of them run.
    dusk::interp::particle::clear_live_positions();

    // Full body IK: poses the body's arms onto the tracked hands. Before
    // the item refreshes, which read the body's item joints.
    if (view_class* ikView = dComIfGd_getView()) {
        const float ikYaw = screenMode ? 0.0f : dusk::vr::getSmoothTurnYawRad();
        // The (hidden) head follows the headset so Link's shadow matches.
        Mtx headWorldRot;
        vr_render::computeHeadWorldRotation(hmdPose, ikYaw, headWorldRot);
        vr_link::refreshFullBodyIkLive(
            vr_link::getVrCameraEyeAnchor(ikView->lookat.eye, &hmdPose.position, ikYaw),
            dusk::vr::getHeadMoveAngleS(), &headWorldRot);
    }

    // Same fix, same reason, extended to sword/shield (2026-08-09 follow-up
    // -- user-confirmed hands fixed, sword/shield still laggy, same root
    // cause). See refreshTrackedItemMtxLive()'s own comment.
    dusk::vr::refreshTrackedItemMtxLive();
    // Spin-attack charge glow follows the tracked sword (needs the sword
    // placement just above).
    vr_link::refreshSwordChargeEffectLive();
    // Carried pots/bombs/rocks follow the hands at frame rate.
    vr_link::refreshCarriedItemLive();
    // Physically grabbed objects: placed on this frame's hand pose.
    vr_link::refreshPhysicalGrabLive();

    // Same fix, extended further to mHeldItemModel/mpKanteraModel (bow,
    // bottles, lantern, etc.). See refreshTrackedHeldItemMtxLive()'s own
    // comment (vr_link_visibility.hpp).
    dusk::vr::refreshTrackedHeldItemMtxLive();
    // Dominion Rod orb follows the tracked rod (vr_link_visibility.hpp).
    vr_link::refreshCopyRodBallLive();

    // Extends tracking to getLeftItemMatrix()/getRightItemMatrix()
    // themselves (fixes fishing rod/boomerang/nocked arrows/etc. -- see
    // refreshTrackedItemJointMtxLive()'s own comment, vr_link_visibility.hpp).
    dusk::vr::refreshTrackedItemJointMtxLive();

    // Physical bow arrow model (after the item joints above, the un-nocked
    // arrow reads getLeftItemMatrix()).
    vr_link::refreshPhysicalBowArrowLive();
    vr_link::refreshPhysicalSlingshotLive();
    if (vr_link::consumeBowNockEvent()) {
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = g_hapticAction;
        XrHapticVibration vib{XR_TYPE_HAPTIC_VIBRATION};
        vib.duration = 30'000'000;  // ns
        vib.frequency = XR_FREQUENCY_UNSPECIFIED;
        vib.amplitude = 0.5f;
        for (const XrPath hand : {g_leftHandPath, g_rightHandPath}) {
            info.subactionPath = hand;
            xrApplyHapticFeedback(g_session->session(), &info,
                                  reinterpret_cast<const XrHapticBaseHeader*>(&vib));
        }
    }

    // The held (not-yet-thrown) boomerang's OWN base-transform setter only
    // samples getLeftItemMatrix() once per sim tick (see
    // refreshTrackedBoomerangMtxLive()'s own comment) -- re-run it here at
    // real frame rate too, same shape as every other live-refresh above.
    dusk::vr::refreshTrackedBoomerangMtxLive();

    // Same fix, same reason, extended to the fishing rod -- see
    // refreshTrackedFishingRodMtxLive()'s own comment.
    dusk::vr::refreshTrackedFishingRodMtxLive();

    // Same fix, extended to the clawshot's hand-grip models (chain itself
    // deliberately not touched this round -- see
    // refreshTrackedHookshotMtxLive()'s own comment).
    dusk::vr::refreshTrackedHookshotMtxLive();
    }

    // World-space point both eyes anchor their view matrix to this frame --
    // see vr_link::getVrCameraEyeAnchor()'s comment. Computed once (not per
    // eye) since it doesn't depend on which eye is rendering, only on
    // Link's/the camera's state this frame. dComIfGd_getView() is guaranteed
    // non-null here: isViewReady() already returned before reaching this
    // point (see the check above).
    view_class* currentView = dComIfGd_getView();
    // hmdPose.position/smoothTurnYawRad passed through (2026-09-11) for
    // camera-only 6DOF positional tracking -- see getVrCameraEyeAnchor()'s
    // own comment. No-op when the setting is off or before the first real
    // HMD sample this session.
    const float renderYaw = screenMode ? 0.0f : dusk::vr::getSmoothTurnYawRad();
    const cXyz vrCameraEyeAnchor = vr_link::getVrCameraEyeAnchor(
        currentView->lookat.eye, &hmdPose.position, renderYaw);

    // Lighting viewpoint -- see getVrLightingCamera(). Exponential ease of
    // the head yaw toward its current value, frame-rate independent.
    {
        constexpr float kBamsToRad = 3.14159265f / 32768.0f;
        const float headYawRad = static_cast<float>(g_headMoveAngleS) * kBamsToRad;
        if (!g_vrLightCamValid) {
            g_vrLightYawRad = headYawRad;
        } else {
            float delta = headYawRad - g_vrLightYawRad;
            delta = std::remainder(delta, 2.f * 3.14159265f);  // shortest way round
            const float blend =
                1.f - std::exp(-static_cast<float>(pacing.dt) / kVrLightYawTimeConstantSec);
            g_vrLightYawRad = std::remainder(g_vrLightYawRad + delta * blend, 2.f * 3.14159265f);
        }
        g_vrLightEye[0] = vrCameraEyeAnchor.x;
        g_vrLightEye[1] = vrCameraEyeAnchor.y;
        g_vrLightEye[2] = vrCameraEyeAnchor.z;
        g_vrLightCamValid = true;
    }

    // Audio listener -- see getVrAudioListener(). Head-centre view, same
    // construction as beginStereoPass()'s V_c.
    {
        const float yaw = renderYaw;
        vr_render::eyePoseToViewMtx(g_vrAudioViewMtx, hmdPose, hmdPose.position,
                                    vrCameraEyeAnchor, vr_render::kEyePosScale, yaw);
        vr_render::computeHeadWorldRotation(hmdPose, yaw, g_vrHeadWorldRot);
        const cXyz fwd = vr_render::computeHeadWorldForward(hmdPose, yaw);
        g_vrAudioEye[0] = vrCameraEyeAnchor.x;
        g_vrAudioEye[1] = vrCameraEyeAnchor.y;
        g_vrAudioEye[2] = vrCameraEyeAnchor.z;
        g_vrAudioCenter[0] = vrCameraEyeAnchor.x + fwd.x * 100.f;
        g_vrAudioCenter[1] = vrCameraEyeAnchor.y + fwd.y * 100.f;
        g_vrAudioCenter[2] = vrCameraEyeAnchor.z + fwd.z * 100.f;
        g_vrListenerPos[0] = vrCameraEyeAnchor.x;
        g_vrListenerPos[1] = vrCameraEyeAnchor.y;
        g_vrListenerPos[2] = vrCameraEyeAnchor.z;
        g_vrAudioValid = true;
    }

    // --- locate both eyes for this frame ---
    XrViewLocateInfo locateInfo{XR_TYPE_VIEW_LOCATE_INFO};
    locateInfo.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    locateInfo.displayTime = time;
    locateInfo.space = base;

    XrViewState viewState{XR_TYPE_VIEW_STATE};
    uint32_t viewCount = 0;
    xrLocateViews(g_session->session(), &locateInfo, &viewState, 0, &viewCount, nullptr);

    std::vector<XrView> views(viewCount, XrView{XR_TYPE_VIEW});
    xrLocateViews(g_session->session(), &locateInfo, &viewState, viewCount, &viewCount,
                  views.data());

    std::vector<XrViewConfigurationView> configViews =
        g_session->enumerateViewConfigurationViews(XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO);

    // --- acquire + wait on the swapchain image for this frame ---
    uint32_t swapchainIndex = 0;
    XrSwapchainImageAcquireInfo acquireInfo{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    // TEMP DIAGNOSTIC (this session): neither of these two calls, nor
    // xrReleaseSwapchainImage/xrEndFrame in submitFrame() below, previously
    // checked their XrResult at all -- a silent failure here would produce
    // exactly "compositor sees the app, gets nothing" with zero evidence
    // anywhere. Added purely to see whether that's what's happening; not a
    // behavior change if these are succeeding.
    const XrResult acquireResult = xrAcquireSwapchainImage(g_session->swapchain(), &acquireInfo, &swapchainIndex);
    if (XR_FAILED(acquireResult)) {
        char msg[128];
        duskVrSnprintf(msg, sizeof(msg),
                    "[dusk::vr::tick] FAILED: xrAcquireSwapchainImage, XrResult=%d\n",
                    static_cast<int>(acquireResult));
        duskVrLog(msg);
        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = 0;
        endInfo.layers = nullptr;
        xrEndFrame(g_session->session(), &endInfo);
        return;
    }

    XrSwapchainImageWaitInfo waitImgInfo{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitImgInfo.timeout = XR_INFINITE_DURATION;
    if (XR_FAILED(xrWaitSwapchainImage(g_session->swapchain(), &waitImgInfo))) {
        duskVrLog("[dusk::vr::tick] FAILED: xrWaitSwapchainImage\n");
        XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g_session->swapchain(), &releaseInfo);
        XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
        endInfo.displayTime = frameState.predictedDisplayTime;
        endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        endInfo.layerCount = 0;
        endInfo.layers = nullptr;
        xrEndFrame(g_session->session(), &endInfo);
        return;
    }

    // GPU-direct swapchain copy (usesGpuDirectSwapchainCopy() -- see
    // Session::sameDeviceAsAurora_'s comment): open access to this frame's
    // swapchain image ONCE here, before either eye's own copy is encoded
    // below -- both eyes write into the same double-wide image/index this
    // frame, so BeginAccess must only be opened once, not once per eye.
    // Full (double-wide) dimensions, matching exactly what startup()'s
    // createSwapchain(eyeWidth * 2, eyeHeight, ...) call actually allocated.
    // beginSwapchainAccessForFrame() now has a real implementation on BOTH
    // branches (D3D12: wraps the real swapchain texture directly, see
    // sameDeviceAsAurora_'s comment; Vulkan: wraps an exported-memory
    // staging image instead, see usesSharedImageGpuDirect_'s/ensureSharedImageResources()'s
    // comment for why Dawn can't touch the real swapchain image on this
    // platform) -- same function name on both, different gating flag per
    // branch since the two GPU-direct mechanisms are independently
    // detected/enabled.
#if !DUSK_VR_XR_GRAPHICS_VULKAN
    if (g_session->usesGpuDirectSwapchainCopy()) {
        g_session->beginSwapchainAccessForFrame(swapchainIndex, g_eyeImageWidth * 2, g_eyeImageHeight);
    }
#else
    if (g_session->usesSharedImageGpuDirect()) {
        g_session->beginSwapchainAccessForFrame(swapchainIndex, g_eyeImageWidth * 2, g_eyeImageHeight);
    }
#endif

    // Space warp (XR_FB_space_warp, Quest): live setting -- acquire the
    // motion-vector/depth swapchain images and open Dawn access to this
    // slot's MV/depth images when it's on. Only the single-pass stereo path
    // produces the one double-wide depth snapshot the MV pass consumes.
    // Every failure inside disables it for the session with a log line.
#if DUSK_VR_XR_GRAPHICS_VULKAN
    // PARKED 2026-09-20: the first in-headset test warped badly (the depth
    // snapshot the MV pass reads came back all-zero -- see vr-mod-notes),
    // and the user asked to shelve it. The whole path stays compiled and
    // wired; flip this to true to resume testing. The settings-tab toggles
    // were removed at the same time (the ConfigVars still exist, inert).
    constexpr bool kSpaceWarpEnabled = false;
    g_session->spaceWarpNewFrame();
    bool spaceWarpFrame = false;
    {
        const bool wanted = !screenMode && kSpaceWarpEnabled &&
                            dusk::getSettings().game.vrSpaceWarp.getValue() &&
                            dusk::getSettings().game.vrSinglePassStereo.getValue() && viewCount == 2;
        const bool available = g_session->spaceWarpAvailable();
        static int s_loggedState = -1;
        const int state = !wanted ? 0 : (available ? 1 : 2);
        if (state != s_loggedState) {
            s_loggedState = state;
            duskVrLog(state == 0   ? "[dusk::vr::tick] space warp: off\n"
                      : state == 1 ? "[dusk::vr::tick] space warp: ON (motion vectors + depth submitted; runtime paces at half rate)\n"
                                   : "[dusk::vr::tick] space warp: requested but unavailable (extension/shared-image path/"
                                     "earlier failure -- see startup log)\n");
        }
        if (wanted && available && g_session->spaceWarpAcquireFrame()) {
            g_session->spaceWarpBeginAccess();
            spaceWarpFrame = true;
        }
    }
#else
    constexpr bool spaceWarpFrame = false;
#endif


    // CONFIRMED this session (m_Do_main.cpp): tick() is called from INSIDE
    // that file's own aurora_begin_frame()/aurora_end_frame() pair (around
    // its line 335), not the other way around -- there's no
    // aurora_begin_frame() call for tick() to make here. See submitFrame()
    // below (called separately, after m_Do_main.cpp's aurora_end_frame())
    // for the other half of what used to be this function.

    std::vector<XrCompositionLayerProjectionView> projViews(viewCount);
    std::vector<PendingEyeReadback> pendingEyes(viewCount);
    g_pendingSubmit.spaceWarp = false;

    // Advance the HUD billboard's damped reference direction once per frame
    // (not per eye) -- see vr_stereo_render.hpp's updateHudSmoothing()/
    // computeHudPose() comments. Added per user feedback that the
    // head-locked panel felt "really shaky" with raw per-frame tracking.
    vr_render::updateHudSmoothing(hmdPose, renderYaw);
    vr_render::updateArmHudFade(pacing.dt);

    // CONFIRMED this session (first HUD-billboard in-headset test came back
    // solid black): mDoGph_drawHud2D() draws nothing until fpcM_DrawIterater()
    // has run at least once this frame -- whatever populates/refreshes the
    // persistent 2D HUD draw-list content (actor updates, meter state, etc.)
    // happens as a side effect of that call, not independently of it. A
    // hand-drawn marker quad in the same capture pass proved the
    // offscreen-pass/GXCopyTex pipeline itself was fine even while this was
    // broken, isolating the problem to content timing specifically. Calling
    // it here, before captureHudBillboard(), guarantees real content is
    // ready for the capture; eye 0/eye 1's own later calls to this same
    // function (inside the loop below) are unaffected -- confirmed via
    // real HUD content (icons, not black) rendering correctly afterward.
    //
    // MEASURED this session: ~0.09-0.14ms/frame during normal gameplay,
    // rising to ~0.5ms combined with captureHudBillboard() below when a
    // menu/pause screen is open (more 2D content to draw, less 3D actor
    // traversal to do) -- under 2-4% of a single frame's budget even at the
    // worst observed moment against a 72-90Hz VR target. Not a measurable
    // perf concern; not worth optimizing further absent new evidence.
    // Screen mode needs this too: captureMapCopy2D() below draws from these
    // lists, and the minimap cannot render inside the protected screen pass.
    fpcM_DrawIterater((fpcM_DrawIteraterFunc)fpcM_Draw);

    // Capture the flat 2D HUD into a shared offscreen texture ONCE, before
    // either eye's protected offscreen pass opens (see captureHudBillboard()'s
    // own comment for why this ordering matters -- GXCreateFrameBuffer only
    // supports one level of nesting, so this must never run between
    // beginEye()/endEye()). Both eyes then draw it as the same stereo
    // billboard (vr_render::drawHudBillboard(), invoked from
    // mDoGph_Painter()'s per-eye HUD call site) instead of each eye
    // redrawing the flat HUD independently at zero disparity.
    //
    // MEASURED this session: ~0.04-0.07ms/frame during normal gameplay,
    // rising to ~0.15-0.49ms when a menu/pause screen is open (more 2D
    // content to draw) -- see fpcM_DrawIterater()'s comment above for the
    // combined-cost assessment against a VR frame budget.
    // Quest perf (2026-09-20, from the per-pass dump): these two captures
    // are 143 + 843 draws (the minimap render alone is more draws than the
    // whole 3D scene per eye) on every RENDER frame, yet everything they
    // show only changes on a SIM tick (30Hz: hearts/rupees/map center/
    // palette are all game-logic state). Re-capture only on frames that ran
    // a sim tick; the captured textures persist (GXCopyTex cache keyed by
    // destination) so the eyes keep sampling the last capture in between.
    // ~60% of those draws gone at 72Hz, nothing visible changes.
    const bool captureThisFrame = pacing.numSimTicks > 0;
    if (!screenMode && captureThisFrame) {
        mDoGph_gInf_c::captureHudBillboard();
    }
    // The minimap render is the single most expensive thing on the Quest's
    // GPU after the scene itself (aurora GPU profiler, 2026-09-20: ~4ms per
    // render at the old 3x size, 843 draws) and in VR it's a small element
    // on the HUD billboard: re-render it on every OTHER sim tick (15Hz).
    static uint32_t s_mapCaptureTicks = 0;
    const bool captureMapThisFrame = captureThisFrame && ((s_mapCaptureTicks++ & 1u) == 0u);

    // ROOT-CAUSED this session: the minimap (and pause-screen map) render
    // their own source texture via a SEPARATE GXCreateFrameBuffer offscreen
    // pass (d_map_path.cpp's dRenderingMap_c::renderingMap(), reached via
    // dComIfGd_drawCopy2D() -> dDlst_list_c::drawCopy2D()), normally
    // triggered once per eye from inside mDoGph_Painter() -- i.e. AFTER
    // beginEye() has already opened that eye's own protected offscreen pass,
    // where nesting a second one would crash (same class of bug as water's
    // reflection capture). renderingMap() has always unconditionally skipped
    // itself there via isRenderingToHeadset(), which -- because that flag is
    // true for this whole function, not just inside an eye pass -- also
    // meant the minimap's texture NEVER got rendered at all during VR,
    // leaving it at whatever uninitialized GPU memory it started with (the
    // reported "black with scattered colorful corruption pixels"). The
    // minimap's actual on-screen picture (mMapJ2DPicture, drawn as part of
    // the flat 2D HUD) was already being captured/displayed correctly by
    // captureHudBillboard() above -- only the texture IT SAMPLES was stale.
    // Fix: render it here instead, once per frame, in this same safe window
    // captureHudBillboard() already uses (no eye pass open yet). renderingMap()
    // and postRenderingMap()'s capture guard were changed from
    // isRenderingToHeadset() to the new, narrower isEyePassOpen() (false
    // here, true during mDoGph_Painter()'s later per-eye call) so it actually
    // runs now instead of skipping again.
    if (captureMapThisFrame) {
        mDoGph_gInf_c::captureMapCopy2D();
    }

    // VR menu billboard, Phase 2 plan step 4 (see vr_stereo_render.hpp's
    // own "VR menu billboard" section comment for the full mechanism):
    // step 3's solid-color test CONFIRMED the draw mechanism works
    // in-headset, so this now copies the REAL RmlUi content each frame.
    // Gated on menuVisible (computed earlier this frame, above, for the
    // menu-gamepad call) so this costs nothing when no document is open.
    if (menuVisible) {
        vr_render::ensureAndCopyMenuBillboardTexture();
    }

    if (screenMode) {
        const uint32_t screenHeight = std::max(720u, (g_eyeImageHeight / 2u / 9u) * 9u);
        const uint32_t screenWidth = screenHeight * 16u / 9u;
        const bool stereo = dusk::getSettings().game.vrScreenModeStereo.getValue();

        if (stereo) {
            // Left eye (eye 0)
            const aurora::gfx::ResolvedTargets leftTargets =
                renderScreenModeGamePass(screenWidth, screenHeight, menuVisible, 0);
            vr_render::copyScreenModeTexture(leftTargets, screenWidth, screenHeight, 0);
            // Right eye (eye 1)
            const aurora::gfx::ResolvedTargets rightTargets =
                renderScreenModeGamePass(screenWidth, screenHeight, menuVisible, 1);
            vr_render::copyScreenModeTexture(rightTargets, screenWidth, screenHeight, 1);
        } else {
            const aurora::gfx::ResolvedTargets screenTargets =
                renderScreenModeGamePass(screenWidth, screenHeight, menuVisible, 0);
            vr_render::copyScreenModeTexture(screenTargets, screenWidth, screenHeight, 0);
        }
    }
    // Desktop mirror: captured from eye 0 (left) inside the loop below,
    // applied once after it. See aurora::gfx::set_present_source_mirror()'s
    // own comment for the mechanism; this is just where VR code decides
    // WHICH texture and WHEN.
    aurora::gfx::ResolvedTargets mirrorEyeTargets;
    bool mirrorIsDoubleWide = false;  // set by the single-pass path below

    // Single-pass stereo (VR_SINGLE_PASS_STEREO_PLAN.md, 2026-09-20): one
    // traversal + painter into one double-wide pass, instanced per eye on
    // the GPU -- see vr_render::beginStereoPass(). The per-eye loop below
    // stays as the A/B reference until this is confirmed in-headset.
    // Everything the loop does per eye happens once here; the per-eye
    // CPU-side positions (aim dot, HUD/menu billboards) are computed
    // against the head-center view and get their disparity from the
    // shader's per-eye correction.
    if (!screenMode && dusk::getSettings().game.vrSinglePassStereo && viewCount == 2) {
        const uint32_t eyeWidth = g_eyeImageWidth;
        const uint32_t eyeHeight = g_eyeImageHeight;
        vr_render::StereoParams stereoParams{
            {views[0].pose, views[1].pose},
            {views[0].fov, views[1].fov},
            eyeWidth,
            eyeHeight,
            hmdPose,
            vrCameraEyeAnchor,
            dusk::vr::getSmoothTurnYawRad(),
        };

        // Direct-render (Quest): draw straight into this frame's shared
        // swapchain image -- see Session::sharedImageRenderTarget(). Off on
        // PC (no shared image there) and whenever the hand-off needs real
        // gamma/channel work; those keep the pooled target + copy below.
        aurora::gfx::ExternalPassTarget directTarget;
        const bool directRender = g_session->sharedImageRenderTarget(&directTarget);

        g_duskVRCurrentEyeIndex = 0;
        // VR object shadows. mDoGph_Painter() renders the shadow maps inside
        // the eye pass, where a nested framebuffer isn't allowed, so in VR
        // they're rendered here, before the pass opens. The shadow list
        // itself is built by the per-sim-tick draw pass (fpcDw_Handler ->
        // mDoGph_BeforeOfDraw resets it, actor draw() refills it) and
        // replayed every frame, like the rest of the draw lists. It must NOT
        // be reset here: actor draw() only runs on sim frames
        // (fpcLf_Draw's draw_interp_frame gate), so a traversal from tick()
        // re-registers nothing and the list stays empty -- the 2026-10-14
        // "no shadows at all" result. Registration stays locked during the
        // pass as a guard against duplicates.
        const bool vrShadows = dusk::getSettings().game.vrShadows.getValue();
        if (vrShadows) {
            const vr_render::StereoViewSetup viewSetup = vr_render::prepareStereoView(stereoParams);
            view_class* view = dComIfGd_getView();
            // Link's shadow is his whole normal body (user choice
            // 2026-10-16), not the first-person hidden version.
            vr_link::withVrShadowCasterModelsShown(
                [view] { dComIfGd_imageDrawShadow(view->viewMtx); });
            GXSetProjection(view->projMtx, GX_PERSPECTIVE);
            g_vrShadowRegistrationLocked = true;
            g_vrShadowsActive = true;
            vr_render::openStereoPass(stereoParams, viewSetup, directRender ? &directTarget : nullptr);
        } else {
            vr_render::beginStereoPass(stereoParams, directRender ? &directTarget : nullptr);
        }
        g_duskVREyePassOpen = true;

        fpcM_DrawIterater((fpcM_DrawIteraterFunc)fpcM_Draw);
        cAPIGph_Painter();

        if (auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer())) {
            cXyz aimDotPos;
            if (getVrAimDotPos(link, aimDotPos)) {
                vr_render::drawAimCrosshair(aimDotPos);
            }
        }
        if (menuVisible) {
            if (!dusk::ui::is_prelaunch_top()) {
                vr_render::drawMenuBillboardBackdrop(vr_render::g_menuBillboardAspectHeightOverWidth);
            }
            vr_render::drawMenuBillboard(&vr_render::g_menuBillboardTexObj,
                                          vr_render::g_menuBillboardAspectHeightOverWidth);
        }

        aurora::gfx::ResolvedTargets targets =
            vr_render::endStereoPass(directRender ? &directTarget : nullptr, spaceWarpFrame);
        g_duskVREyePassOpen = false;
        g_vrShadowsActive = false;
        g_vrShadowRegistrationLocked = false;

#if DUSK_VR_XR_GRAPHICS_VULKAN
        // Space warp: reproject this frame's depth into motion vectors
        // (pushed as an encoder task -- runs on the render worker right
        // after the eye pass's depth snapshot) and stash the layer values.
        if (spaceWarpFrame) {
            SwLayerExtras extras{};
            if (spaceWarpEncodeFrame(stereoParams, targets, eyeWidth, eyeHeight, &extras)) {
                g_pendingSubmit.spaceWarp = true;
                g_pendingSubmit.spaceWarpDeltaPose = extras.appSpaceDeltaPose;
                g_pendingSubmit.spaceWarpNearZ = extras.nearZ;
                g_pendingSubmit.spaceWarpFarZ = extras.farZ;
            }
        }
#endif

        // The desktop mirror gets the whole double-wide image (both eyes side
        // by side); with "Mirror One Eye" on, cropMirrorToSingleEye() (end of
        // tick()) cuts the left eye out of it instead.
        if (targets.colorTexture) {
            mirrorEyeTargets = targets;
            mirrorIsDoubleWide = true;
        }

        for (uint32_t eye = 0; eye < viewCount; ++eye) {
            projViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            projViews[eye].pose = views[eye].pose;
            projViews[eye].fov = views[eye].fov;
            projViews[eye].subImage.swapchain = g_session->swapchain();
            projViews[eye].subImage.imageArrayIndex = 0;
            projViews[eye].subImage.imageRect.offset = {static_cast<int32_t>(eye * eyeWidth), 0};
            projViews[eye].subImage.imageRect.extent = {static_cast<int32_t>(eyeWidth),
                                                        static_cast<int32_t>(eyeHeight)};
            pendingEyes[eye] = PendingEyeReadback{}; // valid = false unless set below
        }

        if (targets.colorTexture && directRender) {
            // Already in the shared image; only the XR-side blit remains
            // (submitFrame()'s finishSharedImageGpuCopy(), keyed off a valid
            // pending entry with the full width).
            pendingEyes[0] = PendingEyeReadback{true, 0, swapchainIndex, eyeWidth * 2, eyeHeight, 0, eyeWidth * 2};
        } else if (targets.colorTexture) {
            // ONE whole-image copy: the rendered target already has the
            // swapchain's double-wide layout, so this is the two-pass path's
            // per-eye copy with the full width and no x offset. Every copy
            // path (encodeSwapchainCopy on both backends, encodeEyeCopy, the
            // gamma compute pass) is sized purely by the width/height/offset
            // it's handed, keyed by eye slot 0.
            const uint32_t fullWidth = eyeWidth * 2;
#if !DUSK_VR_XR_GRAPHICS_VULKAN
            if (g_session->usesGpuDirectSwapchainCopy()) {
                g_session->encodeSwapchainCopy(targets.colorTexture, 0, swapchainIndex, fullWidth, eyeHeight, 0,
                                               aurora::gfx::color_format());
            } else
#else
            if (g_session->usesSharedImageGpuDirect()) {
                g_session->encodeSwapchainCopy(targets.colorTexture, 0, swapchainIndex, fullWidth, eyeHeight, 0,
                                               aurora::gfx::color_format());
            } else
#endif
            {
                g_session->encodeEyeCopy(targets.colorTexture, 0, swapchainIndex, fullWidth, eyeHeight, 0,
                                         aurora::gfx::color_format());
            }
            pendingEyes[0] = PendingEyeReadback{true, 0, swapchainIndex, fullWidth, eyeHeight, 0, fullWidth};
        }
    } else
    for (uint32_t eye = 0; eye < viewCount; ++eye) {
        vr_render::EyeParams eyeParams{
            views[eye].pose,
            views[eye].fov,
            g_eyeImageWidth,
            g_eyeImageHeight,
            hmdPose.position,
            vrCameraEyeAnchor,
            renderYaw,
        };

        // Safe to call unconditionally here: the isViewReady() check earlier
        // in this function already returned before reaching this loop if
        // there's no active gameplay view, so beginEye()'s own internal
        // dComIfGd_getView() (see vr_stereo_render.hpp) is guaranteed
        // non-null at this point.
        g_duskVRCurrentEyeIndex = eye;
        vr_render::beginEye(eyeParams);
        g_duskVREyePassOpen = true;

        if (screenMode) {
            vr_render::drawScreenModeBillboard(static_cast<int>(eye));
        } else {
        fpcM_DrawIterater((fpcM_DrawIteraterFunc)fpcM_Draw);
        cAPIGph_Painter();

        // World-space aim-point marker ("physical crosshair") -- drawn
        // after the world/HUD (cAPIGph_Painter() above) so it's properly
        // depth-tested against real scene geometry, but still inside this
        // eye's open pass. Reuses daAlink_c::mSight, the same shared aim
        // point already driving the flatscreen bow/slingshot/hookshot/
        // boomerang 2D reticle -- see drawAimCrosshair()'s own comment
        // (vr_stereo_render.hpp) for the full "all items" scoping.
        if (auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer())) {
            cXyz aimDotPos;
            if (getVrAimDotPos(link, aimDotPos)) {
                vr_render::drawAimCrosshair(aimDotPos);
            }
        }

        // VR menu billboard, Phase 2 plan step 4 -- real RmlUi content
        // (see the per-frame copy above and vr_stereo_render.hpp's own
        // "VR menu billboard" section comment). aspectHeightOverWidth is
        // now the real RmlUi render-target aspect (updated per frame by
        // ensureAndCopyMenuBillboardTexture()), not a fixed test value.
        // drawMenuBillboardBackdrop() first -- a guaranteed-opaque solid
        // quad at the same position/size, drawn behind the real content
        // (see its own comment: 2026-08-20 fix for VR reading bright/
        // transparent vs. the flatscreen desktop window's correctly dark/
        // opaque appearance for the exact same menu document).
        //
        // EXCEPT the prelaunch/title screen ("the main menu that says
        // play, settings, quit... and has the logo"), per explicit
        // follow-up request: that screen has its own full-bleed background
        // image (prelaunch.rcss's .background/.gradient, unrelated to
        // window.rcss's shared panel styling other RmlUi windows use) and
        // is meant to stay see-through in VR, unlike every other document
        // -- dusk::ui::is_prelaunch_top() is the signal: the start screen
        // must be the TOP document. (is_prelaunch_open() was used until
        // 2026-11-11, but the start screen stays open underneath Settings/
        // Mods opened from it, so those windows lost their backdrop in VR.) Only the solid backdrop is skipped -- the real menu
        // content (text/logo/buttons) still draws normally via
        // drawMenuBillboard() below, just without the opaque quad behind
        // it, so it reads through to the real VR surroundings.
        if (menuVisible) {
            if (!dusk::ui::is_prelaunch_top()) {
                vr_render::drawMenuBillboardBackdrop(vr_render::g_menuBillboardAspectHeightOverWidth);
            }
            vr_render::drawMenuBillboard(&vr_render::g_menuBillboardTexObj,
                                          vr_render::g_menuBillboardAspectHeightOverWidth);
        }
        }

        // TODO: inject hand mesh before resolving the pass:
        // vr_render::HandPayload payload{ eye == 0 ? leftPose : rightPose };
        // aurora::gfx::push_custom_draw(g_handDrawState.typeId, &payload, sizeof(payload));

        aurora::gfx::ResolvedTargets targets = vr_render::endEye();
        g_duskVREyePassOpen = false;

        // Desktop mirror: eye 0 only, and only when this eye actually
        // resolved this frame (targets.colorTexture null means a foreign-
        // pass substitution ate it -- see the comment right below this one
        // for that whole mechanism). A stale prior-frame mirror image is a
        // much smaller problem than trying to mirror a null texture.
        if (eye == 0 && targets.colorTexture) {
            mirrorEyeTargets = targets;
        }

        // ROOT-CAUSED this session (VR_MOD_HANDOFF_10 follow-up): endEye()
        // now uses resolve_pass_checked() internally and returns an empty
        // ResolvedTargets (colorTexture null) when the offscreen pass this
        // eye opened got silently substituted by an ordinary in-game
        // GXCopyTex drain during the scene draw (resolve_pass_into doesn't
        // check is_offscreen() -- see gfx.hpp's comments). Skip this eye's
        // copy entirely this frame rather than encoding a copy from a null/
        // wrong-sized texture -- that was the actual crash. The swapchain
        // image simply keeps last frame's content for this eye.
        if (!targets.colorTexture) {
            pendingEyes[eye] = PendingEyeReadback{}; // valid = false (default)
            projViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            projViews[eye].pose = views[eye].pose;
            projViews[eye].fov = views[eye].fov;
            projViews[eye].subImage.swapchain = g_session->swapchain();
            projViews[eye].subImage.imageArrayIndex = 0;
            projViews[eye].subImage.imageRect.offset = {
                static_cast<int32_t>(eye * eyeParams.width), 0};
            projViews[eye].subImage.imageRect.extent = {
                static_cast<int32_t>(eyeParams.width), static_cast<int32_t>(eyeParams.height)};
            continue;
        }

        // CPU round-trip copy, part 1 of 2 (VR_MOD_HANDOFF_10 #3, revised
        // this session): records the Dawn-side copy via push_encoder_task
        // so it lands on the SAME shared frame encoder as everything else,
        // in-order, right after resolve_pass's own snapshot copy -- see
        // vr_xr_submit.hpp's Session::encodeEyeCopy comment for the full
        // root-cause chain (the previous single-call version submitted its
        // own copy BEFORE aurora_end_frame's Submit() had run at all, i.e.
        // before colorTexture's write was even on the GPU queue -- that's
        // the actual crash cause, not just a missing usage flag).
        //
        // dstXOffset matches projViews[eye].subImage.imageRect.offset below --
        // same double-wide-swapchain math (eye * eyeParams.width), kept in
        // sync deliberately since both describe where this eye lands in the
        // one physical swapchain image.
        //
        // Part 2 (readbackEyeCopy -- the MapAsync/D3D12-upload/XR-submit
        // half) runs later, in submitFrame() (bottom of this file), called
        // by m_Do_main.cpp right after ITS aurora_end_frame() -- confirmed
        // this session that tick() runs INSIDE m_Do_main.cpp's own
        // aurora_begin_frame()/aurora_end_frame() pair and returns before
        // aurora_end_frame() executes its Submit(). This tick()/submitFrame()
        // split, and moving xrReleaseSwapchainImage()/xrEndFrame() into
        // submitFrame() too, exists because of that.
        // GPU-DIRECT PATH (usesGpuDirectSwapchainCopy(), see Session::
        // sameDeviceAsAurora_'s comment): replaces the CPU round trip
        // (encodeEyeCopy() + submitFrame()'s later readbackEyeCopy()) with
        // one same-device GPU copy straight into the swapchain image,
        // already BeginAccess'd once this frame above.
        // encodeSwapchainCopy() now has a real implementation on both
        // branches (see beginSwapchainAccessForFrame()'s call site above
        // for the same reasoning) -- D3D12 writes straight into the real
        // swapchain texture; Vulkan writes into an exported-memory staging
        // image instead (see usesSharedImageGpuDirect_'s comment).
#if !DUSK_VR_XR_GRAPHICS_VULKAN
        if (g_session->usesGpuDirectSwapchainCopy()) {
            g_session->encodeSwapchainCopy(
                targets.colorTexture, eye, swapchainIndex, eyeParams.width, eyeParams.height,
                eye * eyeParams.width, aurora::gfx::color_format());
        } else
#else
        if (g_session->usesSharedImageGpuDirect()) {
            g_session->encodeSwapchainCopy(
                targets.colorTexture, eye, swapchainIndex, eyeParams.width, eyeParams.height,
                eye * eyeParams.width, aurora::gfx::color_format());
        } else
#endif
        {
            g_session->encodeEyeCopy(
                targets.colorTexture, eye, swapchainIndex, eyeParams.width, eyeParams.height,
                eye * eyeParams.width, aurora::gfx::color_format());
        }

        pendingEyes[eye] = PendingEyeReadback{
            true, eye, swapchainIndex, eyeParams.width, eyeParams.height, eye * eyeParams.width,
            eyeParams.width * 2};

        projViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
        projViews[eye].pose = views[eye].pose;
        projViews[eye].fov = views[eye].fov;
        projViews[eye].subImage.swapchain = g_session->swapchain();
        projViews[eye].subImage.imageArrayIndex = 0;
        // Double-wide single swapchain (decided in startup(), see its comment):
        // eye 0 (left) occupies the left half, eye 1 (right) the right half.
        // Relies on OpenXR's view ordering convention (view 0 = left, view 1 =
        // right for XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) -- confirmed
        // correct this session via the FOV asymmetry (each view's angleLeft/
        // angleRight is wider on its own outward side), and via a from-scratch
        // math derivation of eyeFovToProjMtx's off-center term that fixed the
        // actual crossed-eyes bug (see vr_stereo_render.hpp).
        projViews[eye].subImage.imageRect.offset = {
            static_cast<int32_t>(eye * eyeParams.width), 0};
        projViews[eye].subImage.imageRect.extent = {
            static_cast<int32_t>(eyeParams.width), static_cast<int32_t>(eyeParams.height)};
    }

    // Desktop mirror (user request 2026-08-10): show eye 0's just-rendered
    // frame on the desktop window instead of leaving it stale/blank, which
    // is what happens today since m_Do_main.cpp skips the normal flatscreen
    // draw whenever tick() actually renders stereo eyes (see its own
    // "REMOVED this session: a temporary desktop-mirror hack" comment --
    // drawing the whole scene a SECOND time for the desktop was tried and
    // reverted there, confirmed to corrupt state several systems assume
    // runs exactly once per frame). This is a different mechanism entirely:
    // no second draw, just pointing aurora's own present-resample pass
    // (already runs every frame regardless) at a texture that's already
    // been fully rendered for the VR submission. Safe to call unconditionally
    // -- set_present_source_mirror() itself no-ops if mirrorEyeTargets never
    // got populated this frame (eye 0 never resolved).
    if (dusk::getSettings().game.vrDesktopMirror) {
#if !defined(TARGET_ANDROID) && !defined(__ANDROID__)
        // "Mirror One Eye": crop the left eye to the window's shape so it fills
        // the window. Not on standalone: no desktop window there, and the
        // mirror source's size also sets the menu overlay's canvas.
        if (dusk::getSettings().game.vrMirrorSingleEye && mirrorEyeTargets.colorTexture) {
            const AuroraWindowSize win = aurora::window::get_window_size();
            const uint32_t winW = win.native_fb_width != 0 ? win.native_fb_width : win.fb_width;
            const uint32_t winH = win.native_fb_height != 0 ? win.native_fb_height : win.fb_height;
            // Single-pass stereo resolves both eyes side by side (left eye in
            // the left half); two-pass resolves eye 0 alone.
            const uint32_t eyeRegionWidth = mirrorIsDoubleWide ? mirrorEyeTargets.width / 2
                                                               : mirrorEyeTargets.width;
            mirrorEyeTargets =
                vr_render::cropMirrorToSingleEye(mirrorEyeTargets, eyeRegionWidth, winW, winH);
        }
#endif
        aurora::gfx::set_present_source_mirror(mirrorEyeTargets);
        // Paired with the reset in tick()'s "reset up front" block -- see
        // aurora::rmlui::set_force_no_backdrop()'s own comment for the real
        // feedback-loop bug this exists to prevent: RmlUi's backdrop-blur
        // content would otherwise sample THIS SAME frame's VR eye texture
        // (present_source(), now mirror-overridden), which itself already
        // contains the menu billboard drawn from LAST frame's RmlUi output
        // -- an unbounded circular dependency, not a cosmetic bug (found
        // 2026-08-16 via a real in-headset report: "my view is looping in
        // the window"). Gated on the mirror having actually been set THIS
        // frame (colorTexture non-null), matching
        // set_present_source_mirror()'s own no-op condition -- if the
        // mirror didn't take (eye 0 never resolved), present_source() falls
        // back to the normal internal framebuffer, which isn't part of this
        // loop at all, so there's nothing to guard against.
        if (mirrorEyeTargets.colorTexture) {
            aurora::rmlui::set_force_no_backdrop(true);
        }
    }

    // NEW this session (split from what used to be tick()'s tail): we can't
    // call readbackEyeCopy(), xrReleaseSwapchainImage(), or xrEndFrame() yet
    // -- readbackEyeCopy() needs this frame's aurora_end_frame() (called by
    // m_Do_main.cpp AFTER tick() returns, per its own loop structure -- see
    // submitFrame()'s comment) to have actually run its Submit() first.
    // Releasing the swapchain image or calling xrEndFrame before that would
    // hand the image back to the runtime (or let it composite) before pixels
    // are actually written into it. Stash what submitFrame() needs instead.
    g_pendingSubmit.eyes = std::move(pendingEyes);
    g_pendingSubmit.projViews = std::move(projViews);
    g_pendingSubmit.frameState = frameState;
    g_pendingSubmit.base = base;
    g_pendingSubmit.viewCount = viewCount;
    g_hasPendingFrameSubmit = true;
}

// NEW this session: the other half of what used to be tick()'s tail end,
// split out because of a confirmed ordering bug (see
// vr_xr_submit.hpp's Session::encodeEyeCopy/readbackEyeCopy comment for the
// root cause). tick() is called from INSIDE m_Do_main.cpp's
// aurora_begin_frame()/aurora_end_frame() pair and returns well before
// aurora_end_frame() runs -- so anything that depends on this frame's Dawn
// copy having actually been submitted to the GPU (readbackEyeCopy) can't
// happen inside tick() itself. Call this once, right after
// m_Do_main.cpp's aurora_end_frame() -- NOT inside the begin/end pair.
//
// Safe to call unconditionally every frame: if tick() didn't actually
// render stereo eyes this frame (no session, shouldRender==false, no ready
// gameplay view -- all of which already called their own complete
// xrEndFrame with an empty layer list and returned early), g_hasPendingFrameSubmit
// stays false and this is a no-op.
void submitFrame() {
    if (!g_hasPendingFrameSubmit) {
        return;
    }
    g_hasPendingFrameSubmit = false;

    // ROOT-CAUSED this session: aurora_end_frame() only ENQUEUES this
    // frame's work onto Aurora's render worker thread (render_worker::
    // enqueue_end_frame in common.cpp) and returns immediately -- it does
    // NOT wait for that thread to actually run it. The per-eye encoder
    // task pushed in tick() (Session::encodeEyeCopy, via push_encoder_task)
    // is likewise just queued when called and replayed later on that same
    // worker thread (common.cpp's enqueue_pass/execute_encoder_task), which
    // is where the actual CopyTextureToBuffer into each eye's
    // cpuCopyBuffers_[eyeIndex] happens. Without waiting for that, this
    // loop's MapAsync below could run concurrently with the worker thread
    // still recording/submitting that same CopyTextureToBuffer against the
    // identical wgpu::Buffer -- a genuine cross-thread race, not just the
    // eyeIndex/swapchainIndex aliasing fixed earlier -- which is exactly
    // what "WebGPU error 2: Concurrent buffer operations are not allowed"
    // on MapAsync reported. aurora::gfx::synchronize() (gfx.hpp) blocks
    // until the render worker has fully drained its queue, so by the time
    // it returns here, this frame's copy is guaranteed to have actually
    // executed and been submitted -- safe to MapAsync after that.
    aurora::gfx::synchronize();

    for (const auto& eye : g_pendingSubmit.eyes) {
        // NEW this session (VR_MOD_HANDOFF_10 follow-up, option (c)): skip
        // an eye tick() marked invalid -- encodeEyeCopy() was never called
        // for it this frame (endEye() detected a foreign pass substitution
        // and returned early), so there's no new Dawn-side copy to read
        // back. Calling readbackEyeCopy() anyway would just re-upload
        // whatever stale data is already in this index's readback buffer
        // from a previous frame.
        if (!eye.valid) {
            continue;
        }
        g_session->readbackEyeCopy(eye.eyeIndex, eye.swapchainIndex, eye.eyeWidth, eye.eyeHeight,
                                    eye.dstXOffset, aurora::gfx::color_format());
    }

#if DUSK_VR_XR_GRAPHICS_VULKAN
    // SHARED-IMAGE GPU-DIRECT PATH (see Session::usesSharedImageGpuDirect_'s
    // comment): readbackEyeCopy() above already no-op'd for every eye on
    // this path (see its own early-return) -- do the ONE real, whole-frame
    // GPU-side copy here instead, using whichever eye this frame actually
    // rendered (both eyes share the same swapchainIndex/eyeHeight; the
    // width passed must be the FULL double-wide image, not one eye's
    // half, matching exactly what beginSwapchainAccessForFrame() was
    // called with earlier in tick()).
    if (g_session->usesSharedImageGpuDirect()) {
        for (const auto& eye : g_pendingSubmit.eyes) {
            if (!eye.valid) {
                continue;
            }
            g_session->finishSharedImageGpuCopy(eye.swapchainIndex, eye.fullWidth, eye.eyeHeight);
            break;
        }
    }
    // Space warp: the copies into the MV/depth swapchain images (if any)
    // were submitted above; release them (no-op if none were acquired).
    g_session->spaceWarpReleaseFrame();
#endif

    g_session->endAccessAll();

#if !DUSK_VR_XR_GRAPHICS_VULKAN
    // GPU-DIRECT PATH, intermediate-texture variant (see Session::
    // ensureIntermediateTexture()'s comment): readbackEyeCopy() above
    // no-op'd for every eye, and endAccessAll() just handed the typed
    // intermediate back from Dawn -- now do the ONE raw same-queue copy of
    // the whole double-wide image into the real swapchain image. Must sit
    // after endAccessAll() and before xrReleaseSwapchainImage(). Width is
    // the FULL double-wide image, matching beginSwapchainAccessForFrame().
    if (g_session->usesIntermediateSwapchainCopy()) {
        for (const auto& eye : g_pendingSubmit.eyes) {
            if (!eye.valid) {
                continue;
            }
            g_session->finishIntermediateSwapchainCopy(eye.swapchainIndex, eye.fullWidth, eye.eyeHeight);
            break;
        }
    }
#endif

    XrSwapchainImageReleaseInfo releaseInfo{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    // TEMP DIAGNOSTIC (this session): see tick()'s matching comment above.
    if (XR_FAILED(xrReleaseSwapchainImage(g_session->swapchain(), &releaseInfo))) {
        duskVrLog("[dusk::vr::submitFrame] FAILED: xrReleaseSwapchainImage\n");
    }

#if DUSK_VR_XR_GRAPHICS_VULKAN
    // Space warp: chain the per-eye motion-vector/depth info onto the
    // projection views -- only when this frame's copies really landed
    // (spaceWarpLayerInfo() says so), otherwise the runtime just composites
    // this frame normally.
    if (g_pendingSubmit.spaceWarp) {
        for (uint32_t eye = 0; eye < g_pendingSubmit.viewCount && eye < 2; ++eye) {
            XrCompositionLayerSpaceWarpInfoFB& info = g_pendingSubmit.spaceWarpInfo[eye];
            if (g_session->spaceWarpLayerInfo(eye, &info)) {
                info.appSpaceDeltaPose = g_pendingSubmit.spaceWarpDeltaPose;
                info.nearZ = g_pendingSubmit.spaceWarpNearZ;
                info.farZ = g_pendingSubmit.spaceWarpFarZ;
                g_pendingSubmit.projViews[eye].next = &info;
            } else {
                g_pendingSubmit.projViews[eye].next = nullptr;
            }
        }
    }
#endif

    XrCompositionLayerProjection projLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projLayer.space = g_pendingSubmit.base;
    projLayer.viewCount = g_pendingSubmit.viewCount;
    projLayer.views = g_pendingSubmit.projViews.data();
    // Super Resolution (game.vrSuperResolution, standalone): runtime-side
    // edge-aware sharpening of this layer.
    XrCompositionLayerSettingsFB layerSettings{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
    layerSettings.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
    if (g_hasLayerSettings && dusk::getSettings().game.vrSuperResolution.getValue()) {
        projLayer.next = &layerSettings;
    }

    const XrCompositionLayerBaseHeader* layers[] = {
        reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projLayer)};

    XrFrameEndInfo endInfo{XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = g_pendingSubmit.frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = 1;
    endInfo.layers = layers;

    if (XR_FAILED(xrEndFrame(g_session->session(), &endInfo))) {
        duskVrLog("[dusk::vr::submitFrame] FAILED: xrEndFrame\n");
    }

    // Model-replay stats accumulate every frame; nothing logs them anymore,
    // so just reset them to keep the counters from growing all session.
    (void)dusk::interp::material::take_replay_stats();

}

}  // namespace dusk::vr

// ---------------------------------------------------------------------------
// Mod-facing VR pose (sdk/include/mods/vr_pose.h). Mods resolve this by name
// at runtime, so it's a plain C symbol and must keep its signature. Used by
// the Crests of Courage VR fork to show VR players' head and hands to others.
// ---------------------------------------------------------------------------
#include "mods/vr_pose.h"

namespace dusk::vr {
namespace {
// Whether Link's arms are on the tracked hands right now, i.e. what the VR
// player sees of their own arms: the same exclusions as
// vr_link::isFullBodyIkActive(), minus the Full Body setting itself (with it
// off the body's arms are hidden locally, but the hands still track).
bool isTrackedHandPoseShareable(daAlink_c* link) {
    return !link->checkWolf() &&
           (!link->checkModeFlg(daAlink_c::MODE_SWIMMING) || vr_link::isPhysicalSwimMode(link)) &&
           !vr_link::isCrawling(link) && link->getClothesChangeWaitTimer() == 0 &&
           !link->checkSpinnerRide() && !link->checkSpinnerReady() &&
           !vr_link::isHandTrackingSuspended(link);
}

void copyMtx34(float (*dst)[4], const Mtx src) {
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) dst[r][c] = src[r][c];
    }
}
}  // namespace
}  // namespace dusk::vr

extern "C" bool dusk_vr_get_player_pose(DuskVrPlayerPose* out) {
    using namespace dusk::vr;
    if (out == nullptr || out->size < 2 * sizeof(uint32_t)) return false;
    const uint32_t callerSize = out->size;
    DuskVrPlayerPose pose{};
    auto* link = static_cast<daAlink_c*>(dComIfGp_getLinkPlayer());
    if (g_vrAudioValid && isImmersiveVr() && link != nullptr && vr_link::isFirstPerson(link) &&
        !dComIfGp_isPauseFlag())
    {
        pose.flags |= DUSK_VR_POSE_HEAD;
        copyMtx34(pose.head, g_vrHeadWorldRot);
        for (int i = 0; i < 3; ++i) pose.head[i][3] = g_vrAudioEye[i];
        // Drawn body turned to the head yaw: Full Body's head anchor
        // (refreshFullBodyIkLive(), off on Epona) or Attach Body Rotation.
        const bool anchored = vr_link::detail::s_bodyAnchorValid && !link->checkReinRide();
        if (anchored || vr_link::isVrForcingBodyYawToHeadset(link)) {
            pose.flags |= DUSK_VR_POSE_BODY_YAW;
            pose.bodyYaw = g_headMoveAngleS;
        }
        if (isTrackedHandPoseShareable(link)) {
            Mtx m;
            if (vr_link::getTrackedHandJointMtx(true, m)) {
                copyMtx34(pose.leftHand, m);
                pose.flags |= DUSK_VR_POSE_LEFT_HAND;
            }
            if (vr_link::getTrackedHandJointMtx(false, m)) {
                copyMtx34(pose.rightHand, m);
                pose.flags |= DUSK_VR_POSE_RIGHT_HAND;
            }
        }
    }
    pose.size = callerSize;
    std::memcpy(out, &pose, std::min<size_t>(callerSize, sizeof(pose)));
    return pose.flags != 0;
}
