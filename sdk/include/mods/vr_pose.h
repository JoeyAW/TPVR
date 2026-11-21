#pragma once

/*
 * VR player pose for mods (VR builds of Dusklight only).
 *
 * Lets a mod read where the local VR player's head and tracked hands are, e.g. to show
 * them to other players in a multiplayer mod. Builds without VR don't have this function,
 * so resolve it at runtime instead of linking it:
 *
 *     void* addr = nullptr;
 *     if (svc_hook->resolve(mod_ctx, DUSK_VR_GET_PLAYER_POSE_SYMBOL, &addr, nullptr) == MOD_OK)
 *         getPose = reinterpret_cast<DuskVrGetPlayerPoseFn>(addr);
 *
 * Mods may keep their own copy of this header: the struct only ever grows at the end,
 * and `size` tells the game how much of it the caller has.
 *
 * Matrices are 3x4 row-major like the game's Mtx (column 3 = translation), world space.
 */

#include <stdint.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define DUSK_VR_GET_PLAYER_POSE_SYMBOL "dusk_vr_get_player_pose"

enum DuskVrPoseFlags {
    /* The headset is showing the game in immersive first person from Link's head. */
    DUSK_VR_POSE_HEAD = 1u << 0u,
    /* Link's hands follow the tracked controllers this frame (left / right). */
    DUSK_VR_POSE_LEFT_HAND = 1u << 1u,
    DUSK_VR_POSE_RIGHT_HAND = 1u << 2u,
    /* bodyYaw is valid: the drawn body is turned away from Link's real facing. */
    DUSK_VR_POSE_BODY_YAW = 1u << 3u,
};

typedef struct DuskVrPlayerPose {
    /* Set by the caller to sizeof(DuskVrPlayerPose) as it knows it. */
    uint32_t size;
    /* DuskVrPoseFlags; 0 when there's nothing to show (not in VR, third person, menus...). */
    uint32_t flags;
    /*
     * Head: rotation columns are Link-head axes (0 = his left, 1 = up, 2 = forward, the
     * frame where an identity rotation faces +Z), translation = the camera eye point. On
     * Link's skeleton the head joint's world rotation is head * (the head joint's rest
     * rotation relative to the model root), which is how the game poses its own head.
     */
    float head[3][4];
    /*
     * Hands: the exact world matrices the game gives Link's hand joints (body joints
     * 9 = left, 0xE = right) while tracking.
     */
    float leftHand[3][4];
    float rightHand[3][4];
    /*
     * Added 2026-11-20. The yaw Link's body is DRAWN facing (game binary angle, same units as
     * shape_angle.y): with Full Body's "Body Follows Headset" or "Attach Body Rotation to
     * Headset" the game turns the drawn body to the headset while shape_angle stays put.
     * Only meaningful with DUSK_VR_POSE_BODY_YAW.
     */
    int32_t bodyYaw;
} DuskVrPlayerPose;

/* Returns false (and sets out->flags = 0) when there's no VR pose at all. */
typedef bool (*DuskVrGetPlayerPoseFn)(DuskVrPlayerPose* out);

#ifdef __cplusplus
}
#endif
