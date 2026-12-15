#pragma once

extern float AdjustFieldOfView(float fieldOfView, float aspectRatio);

// VR: moves a screen position the game projected (1280x720 space) onto the HUD
// panel, where the direction it stands for crosses it. False when not in stereo.
// Given the target's depth along the game camera's view axis (game units, 0 when
// unknown), markerScale receives the HUD panel scale that puts the position at
// the target ([VR] VRHudMarkerDepth; 0 when there is none, see
// Video::SetVRHudMarkerScale).
extern bool MapVRScreenPosition(float& x, float& y, float viewDepth = 0.0f, float* markerScale = nullptr);

// VR: HUD markers at their target's depth. ComputeScreenPosition notes the x it
// returned (its caller's canvas) and the marker scale; the CSD scene then moved
// to that x (CScene::SetPosition, after the move) keeps the scale, which is the
// one to render the scene with while its translation stays the same (0 for
// none).
extern void NoteVRMarkerProjection(float x, float markerScale, bool withMatrix);
extern void NoteVRSceneMoved(uint32_t scene, float x);
extern float GetVRSceneMarkerScale(uint32_t scene);

struct VRMarkerStatistics
{
    uint32_t projections;
    uint32_t projectionsWithDepth;
    uint32_t projectionsWithoutMatrix;
    uint32_t scenesMoved;
    uint32_t scenesRendered;
};

// The counts since the last call (for the VR log).
extern VRMarkerStatistics TakeVRMarkerStatistics();
