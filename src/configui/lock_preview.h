#pragma once

#include "common/config.h"
#include <vector>

// Read-only lock-screen renderer for the local developer settings app.
//
// It compiles the product's own LockWindow renderer (src/host/host_window.cpp) into an
// independent off-screen preview surface.  The real host, its service and its binaries are
// never loaded as an application, controlled or modified by this preview.
// Fixed-size BGRA output; nullptr until the first frame has been rendered.
const std::vector<unsigned char>* LockPreviewRender(const Config& cfg, int lang, int outW, int outH);
// true: the enlarged, chrome-free LiquidGlass inspection style. false: real lock-screen geometry
// and typography, used by the font preview on the same read-only renderer.
void LockPreviewSetMaterialMode(bool material);
// Real lock-screen geometry, typography, background fit and login chrome for the style preview.
void LockPreviewSetStyleMode();

// Last rendered frame, valid until the next LockPreviewRender call.  Rows are tightly packed.
const std::vector<unsigned char>* LockPreviewPixels();
int LockPreviewWidth();
int LockPreviewHeight();
void LockPreviewShutdown();
