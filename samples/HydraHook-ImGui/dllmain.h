/*
MIT License

Copyright (c) 2018-2026 Benjamin Höglinger-Stelzer

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
*/

#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstddef>
#include <imgui.h>

#include <HydraHook/Engine/HydraHookCore.h>
#include <HydraHook/Engine/HydraHookDirect3D9.h>
#include <HydraHook/Engine/HydraHookDirect3D10.h>
#include <HydraHook/Engine/HydraHookDirect3D11.h>
#ifdef _WIN64
#include <HydraHook/Engine/HydraHookDirect3D12.h>
#endif

// Scene contract implemented by each sample that links the shared host (dllmain.cpp).
struct OverlayFrameState
{
	bool render;      // Call RenderScene() this frame.
	bool acceptInput; // Forward mouse and keyboard messages to ImGui.
	bool exclusiveInput = false; // Keep keyboard and mouse input out of the game while interactive.
};

// Per-engine state of a scene. Each scene file defines this type. The host places it in the
// same engine custom-context allocation as its own state, so a scene keeps no globals or
// function-local statics.
struct OverlaySceneContext;

// Resolve the scene from a callback's custom context, or nullptr if no context is available.
OverlaySceneContext* OverlaySceneFromContext(void* context) noexcept;
// Extend the host defaults before engine creation, then register scene-specific callbacks after construction.
void OnOverlayConfigureEngine(HYDRAHOOK_ENGINE_CONFIG& cfg);
void OnOverlayEngineHooked(OverlaySceneContext* scene, PHYDRAHOOK_ENGINE engine);

// Size in bytes of the scene's context. Its alignment must not exceed alignof(std::max_align_t).
size_t OverlaySceneContextSize();
// Placement-constructs the context in zeroed memory of OverlaySceneContextSize() bytes.
void OverlaySceneConstruct(OverlaySceneContext* scene);
// Destroys the context without freeing its memory.
void OverlaySceneDestroy(OverlaySceneContext* scene);

// Called once per Present, before ImGui::NewFrame(). Not under the ImGui lock; may run on any render thread.
OverlayFrameState UpdateOverlayState(OverlaySceneContext* scene, bool closeRequested);
// Called right after ImGui::CreateContext() and the default style are set up.
void OnOverlayContextCreated(OverlaySceneContext* scene, ImGuiIO& io);
// Runs even if a callback outlives the drain timeout. Synchronize outstanding readers.
void OnOverlayStopRequested(OverlaySceneContext* scene);
// After engine callbacks drain, before backend teardown. Must tolerate retained renderer resources.
void OnOverlayShutdown(OverlaySceneContext* scene);
void RenderScene(OverlaySceneContext* scene);

IMGUI_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

EVT_HYDRAHOOK_GAME_HOOKED EvtHydraHookGameHooked;
EVT_HYDRAHOOK_GAME_UNHOOKED EvtHydraHookGameUnhooked;
EVT_HYDRAHOOK_GAME_EXIT EvtHydraHookGamePreExit;

EVT_HYDRAHOOK_D3D9_PRESENT EvtHydraHookD3D9Present;
EVT_HYDRAHOOK_D3D9_RESET EvtHydraHookD3D9PreReset;
EVT_HYDRAHOOK_D3D9_RESET EvtHydraHookD3D9PostReset;
EVT_HYDRAHOOK_D3D9_PRESENT_EX EvtHydraHookD3D9PresentEx;
EVT_HYDRAHOOK_D3D9_RESET_EX EvtHydraHookD3D9PreResetEx;
EVT_HYDRAHOOK_D3D9_RESET_EX EvtHydraHookD3D9PostResetEx;

EVT_HYDRAHOOK_D3D10_PRESENT EvtHydraHookD3D10Present;
EVT_HYDRAHOOK_D3D10_RESIZE_BUFFERS EvtHydraHookD3D10PreResizeBuffers;

EVT_HYDRAHOOK_D3D11_PRE_PRESENT EvtHydraHookD3D11Present;
EVT_HYDRAHOOK_D3D11_PRE_RESIZE_BUFFERS EvtHydraHookD3D11PreResizeBuffers;

#ifdef _WIN64
EVT_HYDRAHOOK_D3D12_PRE_PRESENT EvtHydraHookD3D12Present;
EVT_HYDRAHOOK_D3D12_PRE_RESIZE_BUFFERS EvtHydraHookD3D12PreResizeBuffers;
EVT_HYDRAHOOK_D3D12_POST_RESIZE_BUFFERS EvtHydraHookD3D12PostResizeBuffers;
#endif
