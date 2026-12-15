#include "overlay.h"
#include "resources.h"
#include "beacon.h"
#include "surfacemap.h"
#include "camera.h"
#include "depthcap.h"
#include "resolution.h"
#include "log.h"
#include "keybinds.h"
#include "gamepad.h"
#include "menuui.h"
#include "addr.h"
#include "inflight.h"

#include <d3d12.h>
#include <d3dcompiler.h>
#include <mutex>
#include <wrl/client.h>
#include <dxgi1_4.h>
#include <atomic>
#include <array>
#include <fstream>
#include <iomanip>
#include <limits>
#include <string>
#include <thread>
#include <vector>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <cctype>

#include "MinHook.h"
#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"

namespace rs
{
	namespace
	{
		using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
		using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
		using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

		const char* ResolutionProbeLabel(UINT w, UINT h)
		{
			for (const auto& preset : kResolutionPresets)
				if (w == preset.width && h == preset.height) return preset.name;
			return "nonstandard output";
		}

		using CompositeFn = void (*)(void*, void*, void*);
		using FindPassResourceFn = const unsigned char* (*)(void*, const void*);
		CompositeFn originalComposite = nullptr;
		FindPassResourceFn findPassResource = nullptr;

		// Verified from the two input lookups and viewport setup in the 1.16.244 composite.
		// Sample the read-only graph on its recording thread. Never retain a graph pointer.
		void TraceComposite(void* pass)
		{
			static std::atomic<ULONGLONG> nextSample{ 0 };
			auto due = nextSample.load(std::memory_order_relaxed);
			const auto now = GetTickCount64();
			if (now < due || !nextSample.compare_exchange_strong(due, now + 5000)) return;
			__try {
				auto* args = static_cast<void**>(pass);
				auto* desc = static_cast<unsigned char*>(args[0]);
				auto* entries = desc + 0x10;
				if (*reinterpret_cast<const int*>(desc + 8) >= 0)
					entries = *reinterpret_cast<unsigned char**>(entries);
				const auto* ui = findPassResource(args[1], entries);
				const auto* output = findPassResource(args[1], entries + 0x20);
				if (ui && output) {
					RS_VERBOSE_LOG("surface composite: UI input=%p output=%p outputSize=%ux%u RTV table=%p",
						static_cast<const void*>(ui), static_cast<const void*>(output),
						*reinterpret_cast<const UINT*>(output + 0x14), *reinterpret_cast<const UINT*>(output + 0x18),
						*reinterpret_cast<void* const*>(output + 8));
				} else {
					RS_VERBOSE_LOG("surface composite: graph input available=%d output available=%d", ui != nullptr, output != nullptr);
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				nextSample.store(~ULONGLONG{0});
				Log("surface composite: graph trace unavailable, disabling trace");
			}
		}

		struct SmQuad { ImVec2 p[4]; ImU32 col; };
		static_assert(sizeof(SmQuad) == 36); // StructuredBuffer stride, including packed ImGui RGBA
		using Microsoft::WRL::ComPtr;
		ComPtr<ID3D12RootSignature> terrainRoot;
		ComPtr<ID3D12PipelineState> terrainPipeline;
		std::atomic<bool> terrainFailed{ false };
		// A reservation is valid for one Present interval. Lifecycle changes retire old acknowledgements.
		std::atomic<UINT64> terrainFrame{ 1 }, terrainDrawn{ 0 };
		UINT outputWidth = 0, outputHeight = 0;
		bool compatibleOutput = false;
		void CheckOutput(const D3D12_RESOURCE_DESC& bb)
		{
			outputWidth = static_cast<UINT>(bb.Width);
			outputHeight = bb.Height;
			compatibleOutput = bb.Format == DXGI_FORMAT_R8G8B8A8_UNORM && bb.SampleDesc.Count == 1 && bb.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		}

		// Present publishes an immutable upload. A recorded list may not have reached
		// ExecuteCommandLists yet, so a Present fence alone cannot retire that upload.
		struct TerrainBatch {
			ComPtr<ID3D12Resource> upload;
			ComPtr<ID3D12Fence> fence;
			ComPtr<ID3D12CommandQueue> queue;
			UINT64 value = 0;
			UINT count = 0, width = 0, height = 0;
			bool preUI = false;
			int generation = -1;
			bool busy = false;
			ID3D12CommandList* recording = nullptr; // identity only, never dereferenced
		};
		std::array<TerrainBatch, 6> terrainPool;
		std::mutex terrainMutex;
		TerrainBatch* terrainCurrent = nullptr;
		std::atomic<bool> terrainPublished{ false };
		bool terrainWanted = false; // Present thread only
		bool drawPresentBatch = false;
		std::atomic<unsigned> terrainPending{ 0 };

		bool BuildTerrainPipeline(ID3D12Device* device)
		{
			D3D12_ROOT_PARAMETER params[2]{};
			params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
			params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
			params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			params[1].Constants.Num32BitValues = 2;
			params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
			D3D12_ROOT_SIGNATURE_DESC root{ 2, params };
			ComPtr<ID3DBlob> serialized, vs, ps;
			constexpr char shader[] = R"(
				struct Quad { float2 p[4]; uint rgba; };
				StructuredBuffer<Quad> quads : register(t0);
				cbuffer Projection : register(b0) { float2 pixelScale; }
				struct Vertex { float4 pos : SV_Position; float4 color : COLOR; };
				Vertex VS(uint id : SV_VertexID, uint instance : SV_InstanceID) {
					Vertex v;
					Quad q = quads[instance];
					uint rgba = q.rgba;
					float2 p = q.p[id < 2 ? id : 5 - id];
					v.pos = float4(p * pixelScale + float2(-1, 1), 0, 1);
					v.color = float4(rgba & 255, (rgba >> 8) & 255, (rgba >> 16) & 255, rgba >> 24) / 255.0;
					return v;
				}
				float4 PS(Vertex v) : SV_Target { return v.color; }
			)";
			if (FAILED(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, nullptr))
				|| FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&terrainRoot)))
				|| FAILED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr))
				|| FAILED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr))) return false;
			D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
			p.pRootSignature = terrainRoot.Get();
			p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
			p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
			p.SampleMask = UINT_MAX;
			p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
			p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
			p.RasterizerState.DepthClipEnable = TRUE;
			p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
			p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
			p.NumRenderTargets = 1;
			p.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
			p.SampleDesc.Count = 1;
			auto& b = p.BlendState.RenderTarget[0];
			b.BlendEnable = TRUE;
			b.SrcBlend = D3D12_BLEND_SRC_ALPHA;
			b.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
			b.BlendOp = D3D12_BLEND_OP_ADD;
			b.SrcBlendAlpha = D3D12_BLEND_ONE;
			b.DestBlendAlpha = D3D12_BLEND_ZERO;
			b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
			b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE;
			return SUCCEEDED(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&terrainPipeline)));
		}

		void InvalidateTerrain()
		{
			std::lock_guard guard(terrainMutex);
			terrainCurrent = nullptr;
			terrainPublished = false;
			++terrainFrame;
		}

		// Present is the only writer. Unpublish before choosing a slot. The native
		// recorder reserves it under the same lock, then records without the lock.
		bool PublishTerrain(ID3D12Device* device, const std::vector<SmQuad>& quads, int generation, bool preUI)
		{
			TerrainBatch* batch = nullptr;
			{
				std::lock_guard guard(terrainMutex);
				terrainCurrent = nullptr;
				for (auto& slot : terrainPool) {
					if (slot.busy) continue;
					if (slot.value) {
						const auto done = slot.fence->GetCompletedValue();
						if (done == UINT64_MAX || done < slot.value) continue;
					}
					batch = &slot;
					break;
				}
			}
			if (!batch) {
				terrainPublished = false;
				return true; // pool busy, use Present and retry on the next frame
			}
			if (!terrainPipeline && !BuildTerrainPipeline(device)) return false;
			if (!batch->fence && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&batch->fence)))) return false;
			const size_t bytes = quads.size() * sizeof(SmQuad);
			if (!batch->upload || batch->upload->GetDesc().Width < bytes) {
				D3D12_HEAP_PROPERTIES heap{};
				heap.Type = D3D12_HEAP_TYPE_UPLOAD;
				heap.CreationNodeMask = heap.VisibleNodeMask = 1;
				D3D12_RESOURCE_DESC desc{};
				desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
				desc.Width = (bytes + 65535) & ~UINT64(65535);
				desc.Height = desc.DepthOrArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
				desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
				batch->upload.Reset();
				if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
					D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&batch->upload)))) return false;
			}
			void* mapped = nullptr;
			const D3D12_RANGE read{ 0, 0 };
			if (FAILED(batch->upload->Map(0, &read, &mapped))) return false;
			std::memcpy(mapped, quads.data(), bytes);
			batch->upload->Unmap(0, nullptr);
			batch->count = static_cast<UINT>(quads.size());
			batch->generation = generation;
			batch->preUI = preUI;
			batch->width = outputWidth; batch->height = outputHeight;
			std::lock_guard guard(terrainMutex);
			terrainCurrent = batch;
			terrainPublished = true;
			return true;
		}

		TerrainBatch* ReserveTerrain(ID3D12CommandList* list, bool preUI, UINT w = 0, UINT h = 0, UINT64 frame = 0)
		{
			std::lock_guard guard(terrainMutex);
			auto* batch = terrainCurrent;
			if (!batch || batch->preUI != preUI || batch->generation != MapGeneration() || batch->busy) return nullptr;
			if (preUI && (batch->width != w || batch->height != h || frame != terrainFrame || terrainDrawn == frame)) return nullptr;
			batch->busy = true;
			batch->recording = list;
			++terrainPending;
			return batch;
		}

		// Match before forwarding. A game thread can reset/reuse the list as soon
		// as ExecuteCommandLists returns. Keep the upload reserved through Signal.
		using TerrainSubmissions = std::array<TerrainBatch*, terrainPool.size()>;
		void MatchTerrainLists(TerrainSubmissions& submitted, UINT count, ID3D12CommandList* const* lists)
		{
			std::lock_guard guard(terrainMutex);
			size_t i = 0;
			for (auto& slot : terrainPool) {
				if (!slot.recording || std::find(lists, lists + count, slot.recording) == lists + count) continue;
				submitted[i++] = &slot;
				slot.recording = nullptr;
				--terrainPending;
			}
		}

		void TerrainSubmitted(ID3D12CommandQueue* queue, const TerrainSubmissions& submitted)
		{
			for (auto* batch : submitted) {
				if (!batch) break;
				// Consecutive reads of immutable data are ordered on one queue.
				// A different queue cannot supersede an unfinished fence.
				if ((batch->queue && batch->queue.Get() != queue && batch->fence->GetCompletedValue() != batch->value)
					|| FAILED(queue->Signal(batch->fence.Get(), ++batch->value))) {
					if (!terrainFailed.exchange(true)) Log("surface composite: unconfirmed terrain submission, retaining GPU resources");
					continue; // busy remains set, preventing reuse and unload
				}
				if (batch->queue.Get() != queue) batch->queue = queue;
				std::lock_guard guard(terrainMutex);
				batch->busy = false;
			}
		}

		void RecordTerrain(ID3D12GraphicsCommandList* list, const TerrainBatch& batch, UINT w, UINT h)
		{
			const D3D12_VIEWPORT viewport{ 0.f, 0.f, float(w), float(h), 0.f, 1.f };
			const D3D12_RECT scissor{ 0, 0, LONG(w), LONG(h) };
			list->RSSetViewports(1, &viewport);
			list->RSSetScissorRects(1, &scissor);
			list->SetGraphicsRootSignature(terrainRoot.Get());
			list->SetPipelineState(terrainPipeline.Get());
			list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
			list->SetGraphicsRootShaderResourceView(0, batch.upload->GetGPUVirtualAddress());
			const float scale[] = { 2.f / w, -2.f / h };
			list->SetGraphicsRoot32BitConstants(1, 2, scale, 0);
			list->DrawInstanced(4, batch.count, 0, 0);
		}

		void DrawCompositeTerrain(void* graph, void* pass)
		{
			if (terrainFailed.load() || !terrainPublished.load()) return;
			const auto frame = terrainFrame.load();
			__try {
				auto* args = static_cast<void**>(pass);
				auto* desc = static_cast<unsigned char*>(args[0]);
				auto* entries = desc + 0x10;
				if (*reinterpret_cast<const int*>(desc + 8) >= 0)
					entries = *reinterpret_cast<unsigned char**>(entries);
				const auto* output = findPassResource(args[1], entries + 0x20);
				if (!output) return;
				const UINT w = *reinterpret_cast<const UINT*>(output + 0x14);
				const UINT h = *reinterpret_cast<const UINT*>(output + 0x18);
				if (!w || !h || !findPassResource(args[1], entries)) return; // require the native movie input too
				const auto* rtv = *reinterpret_cast<const D3D12_CPU_DESCRIPTOR_HANDLE* const*>(output + 8);
				using GraphContextFn = const unsigned char* (*)(void*);
				const auto context = reinterpret_cast<GraphContextFn>(addr::Resolve(addr::RenderGraphContext));
				if (!rtv || !rtv->ptr || !context) return;
				const auto* data = context(graph);
				if (!data) return;
				auto* list = *reinterpret_cast<ID3D12GraphicsCommandList* const*>(data + 0x60);
				if (!list || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return;
				const auto* batch = ReserveTerrain(list, true, w, h, frame);
				if (!batch) return;
				list->OMSetRenderTargets(1, rtv, FALSE, nullptr);
				RecordTerrain(list, *batch, w, h);
				terrainDrawn = frame;
				static std::atomic<bool> logged{ false };
				if (!logged.exchange(true)) Log("surface composite: recorded pre-UI terrain (%u quads, 1 draw)", batch->count);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				terrainFailed = true;
				terrainDrawn = 0;
				Log("surface composite: terrain draw disabled after a fault");
			}
		}

		void HookComposite(void* renderer, void* graph, void* pass)
		{
			InFlight inflight;
			if (!g_stopping && OverlaySurfaceOn() && SurfaceMapOpen()) {
				if (VerboseLogsEnabled()) TraceComposite(pass);
				DrawCompositeTerrain(graph, pass);
			}
			originalComposite(renderer, graph, pass);
		}

		PresentFn oPresent = nullptr;
		ExecFn    oExec = nullptr;
		ResizeFn  oResize = nullptr;

		// Capture once, so hot reload drains the same direct queue that submitted depth copies.
		std::atomic<ID3D12CommandQueue*> g_queue{ nullptr };

		struct Frame
		{
			ID3D12CommandAllocator* alloc{};
			ID3D12Resource*         backbuf{};
			D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
			UINT64                  fenceVal{};
		};

		bool                         g_init = false;
		bool                         g_failed = false;
		ID3D12Device*                g_dev = nullptr;
		ID3D12DescriptorHeap*        g_srvHeap = nullptr;
		ID3D12DescriptorHeap*        g_rtvHeap = nullptr;
		ID3D12GraphicsCommandList*   g_cl = nullptr;
		ID3D12Fence*                 g_fence = nullptr;
		HANDLE                       g_fenceEvent = nullptr;
		UINT64                       g_fenceCounter = 0;
		std::vector<Frame>           g_frames;
		UINT                         g_rtvInc = 0;
		HWND                         g_hwnd = nullptr;
		DXGI_FORMAT                  g_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;

		bool     g_panelOn = false;          // the Outpost Resources panel (off by default)
		bool     g_miniVisible = false;
		float    g_zoomMini = -1.f;          // half-width of the mini map in metres (zoom keys)
		std::atomic<bool> g_smEnabled{ true };   // draw resources over the in-game Surface Map (also switched by the game-menu button on the UI thread)
		bool     g_smActive = false;          // surface map open (and the overlay on) this frame
		bool g_mapCoordinates = false, g_coordinateDMS = false;
		Snapshot g_snap;

		// ---- settings: which views are open, remembered in Documents\My Games\Starfield\SFSE\OutpostResourceMap\settings.ini
		// so they come back after a restart and after a hot reload. Written only when something changed; a missing or damaged file means defaults.
		struct Settings { bool panel = false, mini = false, surface = true; float zoom = -1.f; float miniInner = 0.f, miniOuter = -1.f, overlayInner = 0.f, overlayOuter = -1.f; bool verbose = false, gameColors = true, mapCoordinates = false, coordinateDMS = false, biome = false; };
		Settings g_savedSettings;
		float g_miniInner = 0.f, g_miniOuter = -1.f, g_overlayInner = 0.f, g_overlayOuter = -1.f;
		Settings CurrentSettings() { return { g_panelOn, g_miniVisible, g_smEnabled, g_zoomMini, g_miniInner, g_miniOuter, g_overlayInner, g_overlayOuter, VerboseLogsEnabled(), UseGameResourceColors(), g_mapCoordinates, g_coordinateDMS, BiomeOverlayEnabled() }; }
		std::filesystem::path SettingsPath() { return DataDir() / L"settings.ini"; }

		// Reject malformed/non-finite numbers; invalid settings retain their current default/value.
		bool ParseSettingNumber(const std::string& text, float& value)
		{
			char* end = nullptr;
			const float v = std::strtof(text.c_str(), &end);
			if (end == text.c_str() || !std::isfinite(v)) return false;
			while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
			if (*end) return false;
			value = v;
			return true;
		}
		BeaconRadius g_beaconRadius;
		float RingRadius(float configured)
		{
			return configured == -1.f ? g_beaconRadius.metres : configured;
		}
		RingRange ResolveRings(float a, float b)
		{
			a = RingRadius(a); b = RingRadius(b);
			if (b < a) std::swap(a, b);
			if (a == 0 || a == b) return { b, 0 };
			return { a, b };
		}
		float MiniMapHalfWidth()
		{
			const float r = ResolveRings(g_miniInner, g_miniOuter).Extent();
			return g_zoomMini == -1.f ? std::clamp((r > 0 ? r : g_beaconRadius.metres) + 100.f, 60.f, 600.f) : g_zoomMini;
		}
		bool MatchesBeacon(float radius)
		{
			return g_beaconRadius.live && std::fabs(radius - g_beaconRadius.metres) < 0.01f;
		}
		ImU32 RingColor(float radius, int alpha)
		{
			return MatchesBeacon(radius) ? IM_COL32(70, 230, 90, alpha) : IM_COL32(255, 220, 60, alpha);
		}
		void RefreshRingState()
		{
			const BeaconRadius current = GetBeaconRadius();
			static bool logged = false;
			static Settings previous;
			const Settings settings = CurrentSettings();
			if (!logged || current.live != g_beaconRadius.live || current.metres != g_beaconRadius.metres
				|| settings.miniInner != previous.miniInner || settings.miniOuter != previous.miniOuter
				|| settings.overlayInner != previous.overlayInner || settings.overlayOuter != previous.overlayOuter) {
				g_beaconRadius = current;
				SetPanelRings(ResolveRings(g_miniInner, g_miniOuter));
				auto logRing = [&](const char* name, float configured) {
					const float radius = RingRadius(configured);
					const char* source = configured == 0 ? "disabled" : configured != -1.f ? "configured"
						: current.live ? "live-beacon-base-record" : "fallback-read-unavailable";
					Log("rings: %s configured=%g resolved=%gm source=%s color=%s", name, configured, radius, source,
						MatchesBeacon(radius) ? "green" : "yellow");
				};
				logRing("miniMapInnerRing", settings.miniInner);
				logRing("miniMapOuterRing", settings.miniOuter);
				logRing("overlayInnerRing", settings.overlayInner);
				logRing("overlayOuterRing", settings.overlayOuter);
				previous = settings; logged = true;
			}
		}

		bool WriteSettings(const Settings& s)
		{
			std::ofstream f(SettingsPath(), std::ios::trunc);
			if (!f) return false;
			f << std::setprecision(std::numeric_limits<float>::max_digits10);
			f << "panel=" << s.panel << "\nminiMap=" << s.mini << "\nsurfaceMap=" << s.surface << "\nminiMapZoom=" << s.zoom << "\n"
				<< "miniMapInnerRing=" << s.miniInner << "\nminiMapOuterRing=" << s.miniOuter
				<< "\noverlayInnerRing=" << s.overlayInner << "\noverlayOuterRing=" << s.overlayOuter << "\nVerboseLogs=" << s.verbose << "\nUseGameResourceColors=" << s.gameColors << "\nmapCoordinates=" << s.mapCoordinates << "\nbiomeOverlay=" << s.biome << "\ncoordinateFormat=" << (s.coordinateDMS ? "dms" : "radians") << "\n";
			f.close();
			return static_cast<bool>(f);
		}

		void LoadSettings()
		{
			std::error_code settingsError;
			const bool missing = !std::filesystem::exists(SettingsPath(), settingsError) && !settingsError;
			SetUseGameResourceColors(true);
			SetBiomeOverlay(false);
			SetVerboseLogs(false); // Missing/invalid VerboseLogs always defaults to off.
			std::ifstream f(SettingsPath());
			std::string line;
			while (f && std::getline(f, line)) {
				const size_t eq = line.find('=');
				if (eq == std::string::npos) continue;
				const std::string key = line.substr(0, eq), val = line.substr(eq + 1);
				const bool on = val.rfind("1", 0) == 0;
				if (key == "panel") g_panelOn = on;
				else if (key == "miniMap") g_miniVisible = on;
				else if (key == "surfaceMap") g_smEnabled = on;
				else if (key == "coordinateFormat") { if (val == "radians") g_coordinateDMS = false; else if (val == "dms") g_coordinateDMS = true; }
				else if (key == "mapCoordinates") { float v; if (ParseSettingNumber(val, v) && (v == 0.f || v == 1.f)) g_mapCoordinates = v == 1.f; }
				else if (key == "biomeOverlay") { float v; if (ParseSettingNumber(val, v) && (v == 0.f || v == 1.f)) SetBiomeOverlay(v == 1.f); }
				else if (key == "UseGameResourceColors") { float v; if (ParseSettingNumber(val, v) && (v == 0.f || v == 1.f)) SetUseGameResourceColors(v == 1.f); }
				else if (key == "VerboseLogs") { float v; if (ParseSettingNumber(val, v) && (v == 0.f || v == 1.f)) SetVerboseLogs(v == 1.f); }
				else if (key == "miniMapZoom") { float z; if (ParseSettingNumber(val, z) && (z == -1.f || (z >= 60.f && z <= 600.f))) g_zoomMini = z; }
				else {
					float* radius = key == "miniMapInnerRing" ? &g_miniInner : key == "miniMapOuterRing" ? &g_miniOuter
						: key == "overlayInnerRing" ? &g_overlayInner : key == "overlayOuterRing" ? &g_overlayOuter : nullptr;
					float r;
					if (radius && ParseSettingNumber(val, r) && (r == -1.f || (r >= 0.f && r <= 1e7f))) *radius = r;
				}
			}
			SetCoordinateDisplayEnabled(g_mapCoordinates);
			g_savedSettings = CurrentSettings();
			if (missing && !WriteSettings(g_savedSettings)) Log("settings: could not create defaults");
			Log("logging: VerboseLogs=%d", VerboseLogsEnabled());
		}

		void FormatGeoAngle(char* out, size_t size, double radians, bool latitude)
		{
			if (!g_coordinateDMS) { snprintf(out, size, "%.6f", radians); return; }
			constexpr double pi = 3.1415926535897932384626433832795;
			const long long ticks = std::llround(std::fabs(radians) * (180.0/pi) * 360000.0);
			const long long degrees = ticks / 360000, minutes = (ticks / 6000) % 60;
			const double seconds = (ticks % 6000) / 100.0;
			const char hemisphere = latitude ? (std::signbit(radians) ? 'S' : 'N') : (std::signbit(radians) ? 'W' : 'E');
			snprintf(out, size, "%lldd %02lld' %05.2f\" %c", degrees, minutes, seconds, hemisphere);
		}

		void SaveSettingsIfChanged()
		{
			const Settings s = CurrentSettings();
			if (s.panel == g_savedSettings.panel && s.mini == g_savedSettings.mini && s.surface == g_savedSettings.surface
			&& std::fabs(s.zoom - g_savedSettings.zoom) < 0.01f
			&& s.miniInner == g_savedSettings.miniInner && s.miniOuter == g_savedSettings.miniOuter
			&& s.overlayInner == g_savedSettings.overlayInner && s.overlayOuter == g_savedSettings.overlayOuter && s.verbose == g_savedSettings.verbose && s.gameColors == g_savedSettings.gameColors && s.mapCoordinates == g_savedSettings.mapCoordinates && s.coordinateDMS == g_savedSettings.coordinateDMS && s.biome == g_savedSettings.biome) return;
			static bool writeFailed = false;
			static DWORD lastFailure = 0;
			const DWORD now = GetTickCount();
			if (writeFailed && now - lastFailure < 5000) return;
			if (WriteSettings(s)) { g_savedSettings = s; writeFailed = false; }
			else { writeFailed = true; lastFailure = now; } // Keep dirty state; retry at most once per five seconds.
		}

		void SrvAlloc(ImGui_ImplDX12_InitInfo* info, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
		{
			static UINT next = 0;
			const UINT inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			auto c = info->SrvDescriptorHeap->GetCPUDescriptorHandleForHeapStart();
			auto g = info->SrvDescriptorHeap->GetGPUDescriptorHandleForHeapStart();
			c.ptr += SIZE_T(next) * inc;
			g.ptr += UINT64(next) * inc;
			++next;
			*cpu = c;
			*gpu = g;
		}
		void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE) {}

		void ReleaseFrames()
		{
			for (auto& f : g_frames) {
				if (f.alloc) f.alloc->Release();
				if (f.backbuf) f.backbuf->Release();
			}
			g_frames.clear();
		}

		// release everything InitImGui created (used when initialisation fails part-way)
		void CleanupInit()
		{
			ReleaseFrames();
			if (g_cl) { g_cl->Release(); g_cl = nullptr; }
			if (g_fence) { g_fence->Release(); g_fence = nullptr; }
			if (g_fenceEvent) { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
			if (g_rtvHeap) { g_rtvHeap->Release(); g_rtvHeap = nullptr; }
			if (g_srvHeap) { g_srvHeap->Release(); g_srvHeap = nullptr; }
			if (g_dev) { g_dev->Release(); g_dev = nullptr; }
		}

		bool WaitFence(ID3D12Fence* fence, UINT64 value)
		{
			auto done = fence->GetCompletedValue();
			if (done < value) {
				if (FAILED(fence->SetEventOnCompletion(value, g_fenceEvent))) return false;
				if (WaitForSingleObject(g_fenceEvent, 2000) != WAIT_OBJECT_0) return false;
				done = fence->GetCompletedValue();
			}
			return done != UINT64_MAX && done >= value;
		}

		bool WaitIdle()
		{
			if (!g_fence || !g_fenceEvent || !g_queue) return false;
			const UINT64 v = ++g_fenceCounter;
			return SUCCEEDED(g_queue.load()->Signal(g_fence, v)) && WaitFence(g_fence, v);
		}

		bool CreateFrames(IDXGISwapChain3* sc, UINT count)
		{
			ReleaseFrames();
			g_frames.resize(count);
			auto h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
			for (UINT i = 0; i < count; ++i) {
				auto& f = g_frames[i];
				if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc)))) return false;
				if (FAILED(sc->GetBuffer(i, IID_PPV_ARGS(&f.backbuf)))) return false;
				f.rtv = h;
				g_dev->CreateRenderTargetView(f.backbuf, nullptr, f.rtv);
				h.ptr += g_rtvInc;
			}
			return true;
		}

		bool InitImGui(IDXGISwapChain* sc)
		{
			IDXGISwapChain3* sc3 = nullptr;
			if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) { Log("overlay: swapchain is not IDXGISwapChain3"); return false; }
			DXGI_SWAP_CHAIN_DESC desc{};
			sc3->GetDesc(&desc);
			g_hwnd = desc.OutputWindow;
			g_fmt = desc.BufferDesc.Format;
			if (FAILED(sc3->GetDevice(IID_PPV_ARGS(&g_dev)))) { Log("overlay: GetDevice failed (not a D3D12 swapchain?)"); sc3->Release(); return false; }

			const UINT n = desc.BufferCount;
			D3D12_DESCRIPTOR_HEAP_DESC sd{};
			sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			sd.NumDescriptors = 64;
			sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			D3D12_DESCRIPTOR_HEAP_DESC rd{};
			rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
			rd.NumDescriptors = n;
			if (FAILED(g_dev->CreateDescriptorHeap(&sd, IID_PPV_ARGS(&g_srvHeap))) ||
				FAILED(g_dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_rtvHeap)))) { sc3->Release(); CleanupInit(); return false; }
			g_rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
			if (!CreateFrames(sc3, n)) { sc3->Release(); CleanupInit(); return false; }
			RECT client{};
			if (g_hwnd) GetClientRect(g_hwnd, &client);
			{
				const D3D12_RESOURCE_DESC bb = g_frames[0].backbuf->GetDesc();
				CheckOutput(bb);
				Log("overlay: startup probe %s; swapchain %ux%u, backbuffer %llux%u, client %ldx%ld", ResolutionProbeLabel(desc.BufferDesc.Width, desc.BufferDesc.Height), desc.BufferDesc.Width, desc.BufferDesc.Height,
					static_cast<unsigned long long>(bb.Width), bb.Height, client.right - client.left, client.bottom - client.top);
			}
			if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_frames[0].alloc, nullptr, IID_PPV_ARGS(&g_cl)))) { sc3->Release(); CleanupInit(); return false; }
			g_cl->Close();
			if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence))) || !(g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr))) { sc3->Release(); CleanupInit(); return false; }

			IMGUI_CHECKVERSION();
			ImGui::CreateContext();
			ImGuiIO& io = ImGui::GetIO();
			io.IniFilename = nullptr;
			io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
			ImGui::StyleColorsDark();
			ImGui_ImplWin32_Init(g_hwnd);

			ImGui_ImplDX12_InitInfo ii;
			ii.Device = g_dev;
			ii.CommandQueue = g_queue;
			ii.NumFramesInFlight = static_cast<int>(n);
			ii.RTVFormat = g_fmt;
			ii.SrvDescriptorHeap = g_srvHeap;
			ii.SrvDescriptorAllocFn = SrvAlloc;
			ii.SrvDescriptorFreeFn = SrvFree;
			if (!ImGui_ImplDX12_Init(&ii)) { sc3->Release(); ImGui_ImplWin32_Shutdown(); ImGui::DestroyContext(); CleanupInit(); return false; }
			sc3->Release();
			Log("overlay: ImGui initialised (%u buffers, fmt %d)", n, int(g_fmt));
			return true;
		}

		// Key presses are latched by a 4 ms polling thread so a tap is never lost between two (possibly slow) frames. The controller is polled on the same thread.
		std::atomic<int> g_actKey[kPadActionCount];   // keyboard presses per action (the controller counts its own: gamepad.h)
		std::atomic<bool> g_inputThreadStarted{ false };
		std::atomic<bool> g_inputStop{ false };
		std::thread*      g_inputThread = nullptr;   // heap pointer: a joinable global std::thread would terminate the process at exit. Joined in OverlayStop

		std::atomic<int> g_featurePress[3]{};

		void InputThread()
		{
			const Keys& k = GetKeys();
			const int keys[kPadActionCount] = { k.panel, k.miniMap, k.zoomIn, k.zoomOut, k.cycle };
			bool prev[kPadActionCount] = {};
			const int featureKeys[] = { k.coordinates, k.palette, k.biome };
			bool featurePrev[3] = {};
			while (!g_inputStop.load()) {
				Sleep(4);
				const bool focused = g_hwnd && GetForegroundWindow() == g_hwnd;
				for (int i = 0; i < kPadActionCount; ++i) {
					const int vk = keys[i];
					const bool d = vk > 0 && vk <= 255 && focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
					if (d && !prev[i]) { g_actKey[i].fetch_add(1); }
					prev[i] = d;
				}
				for (int i = 0; i < 3; ++i) {
					const int vk = featureKeys[i];
					const bool down = vk > 0 && vk <= 255 && focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
					if (down && !featurePrev[i]) g_featurePress[i].fetch_add(1);
					featurePrev[i] = down;
				}
				PadPoll(k.pad, focused);
				SurfaceHoldPoll(k.pad, k.panel > 0 && k.panel <= 255 && (GetAsyncKeyState(k.panel) & 0x8000) != 0, focused);
			}
		}

		void EnsureInputThread() { if (!g_inputThreadStarted.exchange(true)) g_inputThread = new std::thread(InputThread); }

		// on-screen hints show the keys the user has set; an action without a key is left out
		std::string PanelHint()
		{
			const Keys& k = GetKeys();
			std::string s;
			if (k.panel > 0) s += KeyName(k.panel) + " this panel";
			if (k.miniMap > 0) s += std::string(s.empty() ? "" : "   ") + KeyName(k.miniMap) + " mini map";
			return s;
		}

		void DrawMiniMap();

		void DrawSurfaceMapOverlay(const SMCamera& cam);


		// ---- the game's open menus
		// The UI object keeps an array of the menus that are currently up. In plain gameplay it holds only the HUD; every full menu (pause, Tab, map,
		// dialogs, loading) adds the cursor menu and its own entry. We read the class name of each entry from its RTTI.
		std::atomic<bool> g_menuBlocksGame{ false };   // a menu other than the HUD (and the scanner view) is open
		std::atomic<bool> g_menuBlocksMap{ false };    // a menu other than the Surface Map itself (for example its fast-travel prompt) is open
		std::atomic<bool> g_scannerActive{ false };    // the scanner view (MonocleMenu) is open

		bool NameIn(const char* n, std::initializer_list<const char*> list)
		{
			for (const char* s : list) if (std::strcmp(n, s) == 0) return true;
			return false;
		}

		void UpdateMenus()
		{
			static std::uintptr_t s_ui = 0; static bool s_init = false; static DWORD s_t = 0;
			if (!s_init) { s_init = true; const std::uintptr_t g = addr::Resolve(addr::UiGlobal); std::uintptr_t p = 0; if (g && addr::ReadPtr(g, p)) s_ui = p; if (!s_ui) Log("menus: UI object not found - panels stay visible over menus"); }
			if (!s_ui || GetTickCount() - s_t < 50) return;
			s_t = GetTickCount();
			std::uintptr_t cnt = 0, data = 0;
			if (!addr::ReadPtr(s_ui + 0x430, cnt) || !addr::ReadPtr(s_ui + 0x438, data)) return;   // menuArray: element count, then the element pointer
			const unsigned n = static_cast<unsigned>(cnt & 0xFFFFFFFFu);
			if (n > 32 || !data) return;
			bool game = false, map = false, scanner = false;
			std::uintptr_t scannerMenu = 0;
			std::string blockers;   // the menus that count as a prompt over the map (logged when they change, for bug reports)
			for (unsigned i = 0; i < n; ++i) {
				std::uintptr_t m = 0; char nm[96];
				if (!addr::ReadPtr(data + 8ull * i, m) || !m) continue;
				addr::RttiNameOf(m, nm, sizeof(nm));
				if (std::strcmp(nm, ".?AVMonocleMenu@@") == 0) { scanner = true; scannerMenu = m; }
				if (NameIn(nm, { ".?AVHUDMenu@@", ".?AVHUDMessagesMenu@@", ".?AVMonocleMenu@@" })) continue;
				game = true;
				if (!NameIn(nm, { ".?AVStarMapMenu@StarMap@@", ".?AVCursorMenu@@" })) { map = true; blockers += nm; blockers += ' '; }
			}
			static bool scannerSeen = false, lastScanner = false;
			if (!scannerSeen || scanner != lastScanner) {
				ObserveHandscanner(scanner);
				RS_VERBOSE_LOG("handscanner menu: observed=%s menu=%p via validated menu-array poll (50ms), not native scan event", scanner ? "open" : "closed", reinterpret_cast<void*>(scannerMenu));
				scannerSeen = true; lastScanner = scanner;
			}
			static std::string s_lastBlockers;
			if (blockers != s_lastBlockers) { s_lastBlockers = blockers; RS_VERBOSE_LOG("menus: over the map: %s", blockers.empty() ? "(none)" : blockers.c_str()); }
			g_menuBlocksGame = game; g_menuBlocksMap = map; g_scannerActive = scanner;
		}

		void DrawUI()
		{
			RefreshRingState();
			{
				const bool smOpen = SurfaceMapOpen();
				SMCamera cam;
				const bool cameraOK = smOpen && g_smEnabled && GetSurfaceMapCamera(cam);
				g_smActive = g_smEnabled && smOpen && cameraOK;
				if (!g_smActive) DepthClose();
				static int lastState = -1;
				const int state = (smOpen ? 1 : 0) | (cameraOK ? 2 : 0) | (g_smEnabled ? 4 : 0) | (g_menuBlocksMap ? 8 : 0);
				if (state != lastState) { RS_VERBOSE_LOG("surface visibility: open=%d camera=%d enabled=%d menuBlocked=%d", smOpen, cameraOK, g_smEnabled.load() ? 1 : 0, g_menuBlocksMap.load() ? 1 : 0); lastState = state; }
				if (g_smActive) { SetViewsActive(false, true); DrawSurfaceMapOverlay(cam); return; }
				if (smOpen) { SetViewsActive(false, false); return; }   // surface map open with the overlay off: show nothing at all
			}
			if (g_menuBlocksGame) { SetViewsActive(false, false); return; }   // pause, Tab, inventory, loading...: nothing of ours on top of a game menu
			SetViewsActive(g_panelOn, g_miniVisible);
			// no panels at the main menu or on loading screens: the game world is not running, or no planet surface is loaded
			const bool worldOk = WorldActive();
			const bool snapShown = g_snap.valid || g_snap.status.rfind("Unsupported", 0) == 0 || g_snap.status.rfind("Engine", 0) == 0;
			if (g_panelOn && worldOk && snapShown) {
				ImGui::SetNextWindowPos(ImVec2(24.f, 140.f), ImGuiCond_FirstUseEver);
				ImGui::SetNextWindowBgAlpha(0.55f);
				// ImGui paints the title bar of the focused window blue and of every other window black; opening the mini map moves the focus, so the panel's title bar
				// used to change color. Both states use the same color.
				ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImGui::GetStyleColorVec4(ImGuiCol_TitleBg));
				ImGui::Begin("Outpost Resources", nullptr,
					ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings);
				const auto panel = ResolveRings(g_miniInner, g_miniOuter);
				if (!panel.primary) ImGui::TextUnformatted("Area rings disabled");
				else if (g_snap.valid && g_snap.rings != panel) ImGui::TextUnformatted("Scanning...");
				else if (!g_snap.valid) {
					ImGui::TextUnformatted(g_snap.status.c_str());
				} else {
					if (g_snap.lines.empty()) ImGui::TextUnformatted("No resources within this radius");
					bool outer = false;
					for (const auto& l : g_snap.lines) {
						if (l.outerOnly && !outer) { ImGui::TextDisabled("----- Outer Radius -----"); outer = true; }
						ImGui::Text("%-20s %-20s %3.0f%%", l.name.c_str(), l.rarity.c_str(), l.richness * 100.f);
					}
				}
				ImGui::End();
				ImGui::PopStyleColor();
			}
			MapSetInterest(false, 0, 0, 0);
			if (g_miniVisible && worldOk) DrawMiniMap();
		}

		const char* Compass(float deg)
		{
			static const char* n[] = { "N", "NE", "E", "SE", "S", "SW", "W", "NW" };
			int i = static_cast<int>(std::floor((deg + 22.5f) / 45.f)) & 7;
			return n[i];
		}

		void FmtDist(char* buf, size_t n, float m)
		{
			if (m >= 1000.f) snprintf(buf, n, "%.1f km", m / 1000.f); else snprintf(buf, n, "%.0f m", m);
		}

		// Heading-up mini map: the map rotates so the direction the player faces is always up.
		void DrawMiniMap()
		{
			ImGuiIO& io = ImGui::GetIO();
			const float half = MiniMapHalfWidth();
			const float S = 300.f;
			static MapView mv;
			GetMapView(mv, half * 1.45f, 0.f, 0.f, S * 1.45f, nullptr, true, false, true);   // request the corners too: the rotated square needs a larger area
			if (!mv.valid) return;   // no planet surface loaded (main menu, space, loading): draw nothing
			ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 24.f, 140.f), ImGuiCond_Always, ImVec2(1.f, 0.f));
			ImGui::SetNextWindowBgAlpha(0.65f);
			ImGui::Begin("Resource Mini Map", nullptr,
				ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoTitleBar);
			ImGui::BeginGroup();
			const ImVec2 p0 = ImGui::GetCursorScreenPos();
			ImDrawList* dl = ImGui::GetWindowDrawList();
			dl->AddRectFilled(p0, ImVec2(p0.x + S, p0.y + S), IM_COL32(12, 14, 18, 255));
			dl->PushClipRect(p0, ImVec2(p0.x + S, p0.y + S), true);
			const float ppm = S / (2.f * half);
			const ImVec2 c(p0.x + S * 0.5f, p0.y + S * 0.5f);   // the player is always at the centre
			static float s_heading = 0.f;   // follows the game's camera; when that cannot be read for a while, the player's body heading
			{
				static DWORD s_camTick = 0;
				float cy;
				if (GetCameraYaw(&cy)) { s_heading = cy; s_camTick = GetTickCount(); }
				else if (GetTickCount() - s_camTick > 500 || !std::isfinite(s_heading)) s_heading = mv.heading;   // a one-frame miss keeps the last camera heading
			}
			const float sn = std::sin(s_heading), cs = std::cos(s_heading);
			// world offset (east dx, north dy) -> screen, with the facing direction up
			auto toScreen = [&](float dx, float dy) { return ImVec2(c.x + (dx * cs - dy * sn) * ppm, c.y - (dx * sn + dy * cs) * ppm); };
			// Cache both membership and rotation. Keep ImGui's original anti-aliased fill.
			static std::vector<SmQuad> projected;
			static unsigned long long version = 0;
			static float heading = NAN;
			static ImVec2 center;
			const bool changed = version != mv.cellVersion || heading != s_heading || center.x != c.x || center.y != c.y;
			if (changed) {
				projected.clear();
				projected.reserve(mv.biomeCells.size() + mv.cells.size());
				auto project = [&](const MapCellOut& cell, float size) {
					projected.push_back({ { toScreen(cell.x, cell.y), toScreen(cell.x + size, cell.y),
						toScreen(cell.x + size, cell.y + size), toScreen(cell.x, cell.y + size) },
						cell.color == 1 ? IM_COL32(34, 38, 46, 255) : cell.color });
				};
				for (const auto& cell : mv.biomeCells) project(cell, cell.size);
				for (const auto& cell : mv.cells) project(cell, cell.size + 0.6f / ppm);
				version = mv.cellVersion; heading = s_heading; center = c;
			}
			// Reuse ImGui's actual anti-aliased mesh for a stationary mini map. Its indices
			// are relative to the current command, which can start at a new vertex offset.
			static std::vector<ImDrawVert> vertices;
			static std::vector<ImDrawIdx> indices;
			static ImDrawListFlags flags{};
			if (changed || flags != dl->Flags) {
				vertices.clear(); indices.clear(); flags = dl->Flags;
			}
			if (!vertices.empty() && (sizeof(ImDrawIdx) > 2 || dl->_VtxCurrentIdx + vertices.size() < 65536 ||
				(dl->Flags & ImDrawListFlags_AllowVtxOffset))) {
				dl->PrimReserve(static_cast<int>(indices.size()), static_cast<int>(vertices.size()));
				const unsigned base = dl->_VtxCurrentIdx;
				for (auto i : indices) dl->PrimWriteIdx(static_cast<ImDrawIdx>(base + i));
				for (const auto& v : vertices) dl->PrimWriteVtx(v.pos, v.uv, v.col);
			} else {
				const int v0 = dl->VtxBuffer.Size, i0 = dl->IdxBuffer.Size;
				const unsigned base = dl->_VtxCurrentIdx;
				for (const auto& q : projected) dl->AddQuadFilled(q.p[0], q.p[1], q.p[2], q.p[3], q.col);
				const unsigned count = dl->VtxBuffer.Size - v0;
				// A split command has multiple index bases. Leave that case to ImGui.
				if (count && count < 65536 && dl->_VtxCurrentIdx == base + count && vertices.empty()) {
					vertices.assign(dl->VtxBuffer.Data + v0, dl->VtxBuffer.Data + dl->VtxBuffer.Size);
					indices.reserve(dl->IdxBuffer.Size - i0);
					for (int i = i0; i < dl->IdxBuffer.Size; ++i)
						indices.push_back(static_cast<ImDrawIdx>(dl->IdxBuffer[i] - base));
				}
			}
			// Configured display radii, centred on the player.
			{
				const auto range = ResolveRings(g_miniInner, g_miniOuter);
				const float rings[] = { range.primary, range.outer };
				for (int pass = 0; pass < 2; ++pass) {
					const int i = MatchesBeacon(rings[0]) ? 1 - pass : pass; // green last when coincident
					const float r = rings[i], rp = r * ppm;
					if (r <= 0 || !std::isfinite(rp) || rp > S * 1.5f) continue; // wholly outside the clipped mini map
					const ImU32 color = RingColor(r, 220);
					dl->AddCircle(c, rp, color, 64, i == 0 ? 2.f : 1.5f);
					char t[24]; FmtDist(t, sizeof(t), r);
					dl->AddText(ImVec2(c.x + rp * 0.7071f + 2.f, c.y - rp * 0.7071f - 12.f), color, t);
				}
			}
			// player arrow: fixed, pointing up (the map turns instead)
			const float L = 10.f;
			dl->AddTriangleFilled(ImVec2(c.x, c.y - L), ImVec2(c.x - L * 0.55f, c.y + L * 0.6f), ImVec2(c.x + L * 0.55f, c.y + L * 0.6f), IM_COL32(255, 255, 255, 255));
			// north marker on the rim, moving as the map turns
			{
				const ImVec2 n = toScreen(0.f, half * 0.88f);
				dl->AddText(ImVec2(n.x - 4.f, n.y - 7.f), IM_COL32(255, 120, 120, 230), "N");
			}
			dl->PopClipRect();
			dl->AddRect(p0, ImVec2(p0.x + S, p0.y + S), IM_COL32(255, 255, 255, 60));
			ImGui::Dummy(ImVec2(S, S));
			char vd[24]; FmtDist(vd, sizeof(vd), half);
			ImGui::TextDisabled("%s   view +/-%s%s", mv.filter >= 0 ? mv.filterName.c_str() : "all resources", vd, mv.scanning ? "   scanning..." : "");
			static float playerXYZ[3]{};
			static bool playerXYZValid = false, playerXYZSampled = false;
			static DWORD playerXYZTick = 0;
			static int playerXYZGeneration = -1;
			const DWORD coordinateNow = GetTickCount();
			const int coordinateGeneration = MapGeneration();
			if (!playerXYZSampled || coordinateGeneration != playerXYZGeneration || coordinateNow - playerXYZTick >= 1000) {
				playerXYZTick = coordinateNow; playerXYZGeneration = coordinateGeneration; playerXYZSampled = true;
				playerXYZValid = GetPlayerPos(playerXYZ);
			}
			if (playerXYZValid) ImGui::TextDisabled("Player Cell XYZ: %.1f, %.1f, %.1f m", playerXYZ[0], playerXYZ[1], playerXYZ[2]);
			else ImGui::TextDisabled("Player Cell XYZ: unavailable");
			ImGui::TextDisabled("Biome: %s", mv.playerBiome.empty() ? "unavailable" : mv.playerBiome.c_str());
			ImGui::EndGroup();
			ImGui::SameLine();
			ImGui::BeginGroup();
			for (const auto& e : mv.legend) {
				const ImVec2 q = ImGui::GetCursorScreenPos();
				dl->AddRectFilled(q, ImVec2(q.x + 10, q.y + 12), e.color);
				ImGui::Dummy(ImVec2(14, 0));
				ImGui::SameLine();
				if (e.nearest >= 0) { char d[24]; FmtDist(d, sizeof(d), e.nearest); ImGui::Text("%-16s %8s %-2s", e.name.c_str(), d, Compass(e.bearing)); }
				else ImGui::TextDisabled("%-16s  not found yet", e.name.c_str());
			}
			ImGui::EndGroup();
			ImGui::End();
		}

		// ---------------- in-game Surface Map overlay ----------------
		// Projects world points with the game's own view-projection rows (read from its live camera).
		struct Proj
		{
			float M[16];
			float sw, sh;
			inline bool Project(float x, float y, float z, ImVec2& out) const
			{
				const float wc = M[12] * x + M[13] * y + M[14] * z + M[15];
				if (wc < 1.f) return false;
				const float inv = 1.f / wc;
				const float xc = M[0] * x + M[1] * y + M[2] * z + M[3];
				const float yc = M[4] * x + M[5] * y + M[6] * z + M[7];
				out = ImVec2((xc * inv + 1.f) * 0.5f * sw, (1.f - yc * inv) * 0.5f * sh);
				return true;
			}
		};

		// Sample a closed horizontal circle. Only height can change during repair.
		struct SurfaceRing
		{
			static constexpr int limit = 512;
			float radius = 0, spacing = 0;
			int count = 0, supported = 0, spikes = 0, filled = 0;
			ImVec2 offsets[limit], points[limit + 1];
			bool valid[limit + 1]{};
			float z[limit];
			bool terrain = false;

			void SetRadius(float r)
			{
				if (radius == r) return;
				radius = r;
				if (r <= 0) { count = 0; terrain = false; return; }
				// Round up to a multiple of eight, with roughly one vertex per grid cell.
				constexpr float tau = 6.283185307f;
				count = 8 * static_cast<int>(std::clamp(std::ceil(tau * r / 64.f), 9.f, limit / 8.f));
				spacing = tau * r / count;
				for (int i = 0; i < count; ++i) {
					const float angle = tau * i / count;
					offsets[i] = { r * std::cos(angle), r * std::sin(angle) };
				}
			}

			bool Repair()
			{
				supported = spikes = filled = 0;
				// Reject isolated excursions with agreeing shoulders, including across the seam.
				// A sustained step or slope has no matching pair of shoulders.
				bool reject[limit]{};
				for (int i = 0; i < count; ++i) {
					if (!std::isfinite(z[i])) continue;
					const float left = z[(i + count - 1) % count];
					if (!std::isfinite(left)) continue;
					for (int width = 1; width <= 2; ++width) {
						const float right = z[(i + width) % count];
						if (!std::isfinite(right) || std::fabs(right - left) > 12.f) continue;
						const float low = std::min(left, right) - 12.f, high = std::max(left, right) + 12.f;
						const float last = z[(i + width - 1) % count];
						if ((z[i] > high && last > high) || (z[i] < low && last < low)) {
							reject[i] = reject[(i + width - 1) % count] = true;
							break;
						}
					}
				}
				int start = -1;
				for (int i = 0; i < count; ++i) {
					if (reject[i]) { z[i] = NAN; ++spikes; }
					if (std::isfinite(z[i])) { ++supported; start = i; }
				}
				if (supported * 10 < count * 9) return false;
				int prev = start;
				for (int i = start + 1; i <= start + count; ++i) {
					const float end = z[i % count];
					if (!std::isfinite(end)) continue;
					const int missing = i - prev - 1;
					const float begin = z[prev % count];
					if (missing) {
						if (missing * spacing > 24.f || std::fabs(end - begin) > 12.f + missing * spacing) return false;
						for (int k = 1; k <= missing; ++k)
							z[(prev + k) % count] = begin + (end - begin) * k / (missing + 1);
						filled += missing;
					} else if (std::fabs(end - begin) > std::max(32.f, 4.f * spacing)) {
						return false; // unresolved discontinuity: avoid a vertical streak
					}
					prev = i;
				}
				return true;
			}

			void Sample(float x, float y)
			{
				for (int i = 0; i < count; ++i) {
					const auto& d = offsets[i];
					if (!TerrainHeightRobust(x + d.x, y + d.y, &z[i], true)) z[i] = NAN;
				}
				terrain = Repair();
			}

			void Project(const Proj& pr, float x, float y, float plane)
			{
				for (int i = 0; i < count; ++i) {
					const auto& d = offsets[i];
					auto& p = points[i];
					valid[i] = pr.Project(x + d.x, y + d.y, terrain ? z[i] : plane, p)
						&& std::isfinite(p.x) && std::isfinite(p.y);
				}
				points[count] = points[0];
				valid[count] = valid[0];
			}
		};

		// Where the mouse cursor points on the terrain: casts a ray through the cursor pixel using the game's own projection and
		// walks it down until it meets the terrain height grid. Returns false if the cursor is outside the window or over unseen terrain.
		bool CursorGround(const SMCamera& cam, float W, float H, float* gx, float* gy, bool reuseView, const std::shared_ptr<const DepthView>& depth)
		{
			// A stationary pointer need not march through hundreds of height samples.
			// Cache hits and misses until either the ray or the depth publication changes.
			static struct {
				float sx{}, sy{}, x{}, y{};
				bool valid = false, hit = false;
				std::weak_ptr<const DepthView> depth;
			} ray;
			if (!reuseView) ray.valid = false;
			POINT pt;
			RECT rc;
			if (!g_hwnd || !GetCursorPos(&pt) || !ScreenToClient(g_hwnd, &pt) || !GetClientRect(g_hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) return false;
			const float sx = pt.x * W / rc.right, sy = pt.y * H / rc.bottom;
			if (sx < 0 || sy < 0 || sx > W || sy > H) return false;
			if (ray.valid && sx == ray.sx && sy == ray.sy
				&& !depth.owner_before(ray.depth) && !ray.depth.owner_before(depth)) {
				*gx = ray.x; *gy = ray.y;
				return ray.hit;
			}
			ray.valid = true; ray.hit = false; ray.sx = sx; ray.sy = sy; ray.depth = depth;
			const float a = 2.f * sx / W - 1.f, b = 1.f - 2.f * sy / H;
			const float* M = cam.proj;
			const float A[9] = { M[0], M[1], M[2], M[4], M[5], M[6], M[12], M[13], M[14] };
			const float det = A[0] * (A[4] * A[8] - A[5] * A[7]) - A[1] * (A[3] * A[8] - A[5] * A[6]) + A[2] * (A[3] * A[7] - A[4] * A[6]);
			if (std::fabs(det) < 1e-9f) return false;
			const float id = 1.f / det;
			const float inv[9] = {
				(A[4] * A[8] - A[5] * A[7]) * id, (A[2] * A[7] - A[1] * A[8]) * id, (A[1] * A[5] - A[2] * A[4]) * id,
				(A[5] * A[6] - A[3] * A[8]) * id, (A[0] * A[8] - A[2] * A[6]) * id, (A[2] * A[3] - A[0] * A[5]) * id,
				(A[3] * A[7] - A[4] * A[6]) * id, (A[1] * A[6] - A[0] * A[7]) * id, (A[0] * A[4] - A[1] * A[3]) * id };
			auto pointAt = [&](float zv, float& x, float& y, float& z) {   // world point on the cursor ray at view depth zv
				const float rx = a * zv - M[3], ry = b * zv - M[7], rz = zv - M[15];
				x = inv[0] * rx + inv[1] * ry + inv[2] * rz;
				y = inv[3] * rx + inv[4] * ry + inv[5] * rz;
				z = inv[6] * rx + inv[7] * ry + inv[8] * rz;
			};
			const float z0 = cam.dist * 0.2f, z1 = cam.dist * 3.f, step = std::clamp(cam.dist * 0.004f, 2.f, 20.f);
			float prevZ = z0, x, y, z, th;
			bool prevAbove = false, havePrev = false;
			for (float zv = z0; zv <= z1; zv += step) {
				pointAt(zv, x, y, z);
				if (!TerrainHeightKnown(x, y, &th)) { havePrev = false; continue; }
				const bool above = z > th;
				if (havePrev && prevAbove && !above) {            // crossed the surface between prevZ and zv: refine
					float lo = prevZ, hi = zv;
					for (int i = 0; i < 14; ++i) {
						const float mid = 0.5f * (lo + hi);
						pointAt(mid, x, y, z);
						if (TerrainHeightKnown(x, y, &th) && z > th) lo = mid; else hi = mid;
					}
					pointAt(0.5f * (lo + hi), x, y, z);
					ray.hit = true; *gx = ray.x = x; *gy = ray.y = y;
					return true;
				}
				prevAbove = above; prevZ = zv; havePrev = true;
			}
			return false;
		}

		void DrawSurfaceMapOverlay(const SMCamera& cam)
		{
			if (!cam.hasProj) return;
			ImGuiIO& io = ImGui::GetIO();
			const float W = io.DisplaySize.x, H = io.DisplaySize.y;
			if (!(W >= 1 && H >= 1)) return;
			Proj pr;
			std::memcpy(pr.M, cam.proj, sizeof(pr.M));
			pr.sw = W; pr.sh = H;

			DepthTick(g_dev, g_queue, cam, W, H);
			float pp[3]{};
			const bool playerOK = GetPlayerPos(pp);
			static int lastPlayerOK = -1;
			if (lastPlayerOK != static_cast<int>(playerOK)) { RS_VERBOSE_LOG("surface visibility: playerAvailable=%d", playerOK); lastPlayerOK = playerOK; }
			if (!playerOK) return;
			const float focal = W * 0.5f * std::sqrt(cam.proj[0] * cam.proj[0] + cam.proj[1] * cam.proj[1] + cam.proj[2] * cam.proj[2]);   // pixel focal length (the row's length: its sign and direction follow the map's rotation)
			const float half = std::min(6000.f, cam.dist * 1.15f);      // world area to request: about one camera distance around the target
			const float ppm = focal / cam.dist;                         // pixels per metre at the target
			float bnd[4]{};
			const bool haveBounds = GetSurfaceMapBounds(bnd);           // only draw inside the terrain the game has loaded
			// The squares only change when the camera moves, the map data changes, or the terrain heights / depth capture are refreshed. While none of that
			// happens the finished quads are drawn again as they are; that is what keeps a still Surface Map cheap.
			static std::vector<SmQuad> s_quads;
			static bool visibleValid = false;
			static struct {
				bool valid = false, bounded = false, coarse = false, hadDepth = false;
				int generation = -1;
				float tx = 0, ty = 0, tz = 0, dist = 0, W = 0, H = 0, proj[16] = {}, bounds[4] = {};
				long long rev = 0;
				unsigned gridRevision = 0;
				std::weak_ptr<const DepthView> depth;
				DWORD built = 0;
			} s_key;

			const std::shared_ptr<const DepthView> depth = DepthViewLatest(cam);   // the newest depth capture: squares under the ground or behind a ridge are not drawn
			const int mapGeneration = MapGeneration();
			const long long rev = MapRevision();
			const DWORD tickNow = GetTickCount();
			// Level of detail follows the zoom, with some hysteresis so it does not flicker at the boundary: coarse (32 m) squares once the scale bar reaches 250 m,
			// fine (8 m) squares when zoomed in closer. The two are never mixed in one view.
			static bool s_coarseView = false;
			if (s_coarseView ? ppm > 1.25f : ppm < 1.05f) s_coarseView = !s_coarseView;
			MapSetCoarseOnly(s_coarseView);
			const bool camSame = s_key.valid && s_key.generation == mapGeneration && s_key.tx == cam.tx && s_key.ty == cam.ty && s_key.tz == cam.tz && s_key.dist == cam.dist && s_key.W == W && s_key.H == H
				&& std::memcmp(s_key.proj, cam.proj, sizeof(s_key.proj)) == 0;
			// a new depth capture only matters while something moves; for a still map it is applied at most once a second (late-loading terrain)
			const unsigned gridRevision = TerrainRevision();
			const bool differentDepth = depth.owner_before(s_key.depth) || s_key.depth.owner_before(depth);
			const bool depthChanged = differentDepth && (!depth || !s_key.hadDepth || tickNow - s_key.built > 1000);
			static MapView mv;
			const float requestedHalf = std::ceil(half / 128.f) * 128.f + 128.f;
			auto stride = [](float scale, float size) { return std::max(1.f, std::ceil(2.2f / (scale * size))); };
			const float cachedScale = mv.half ? mv.pixels / (2.f * mv.half) : ppm;
			const bool refreshCells = !s_key.valid || s_key.generation != mapGeneration || rev != s_key.rev || s_key.coarse != s_coarseView
				|| std::max(std::fabs(cam.tx - mv.centerX), std::fabs(cam.ty - mv.centerY)) + half > mv.half
				|| mv.half > requestedHalf + 256.f || stride(ppm, 32.f) != stride(cachedScale, 32.f)
				|| (!s_coarseView && stride(ppm, 8.f) != stride(cachedScale, 8.f))
				|| haveBounds != s_key.bounded || (haveBounds && std::memcmp(bnd, s_key.bounds, sizeof(bnd)) != 0);
			const bool heightsChanged = !(gridRevision & 1u) && gridRevision != s_key.gridRevision
				&& (!s_key.gridRevision || tickNow - s_key.built >= 1000);
			const bool rebuild = !camSame || refreshCells || depthChanged || heightsChanged;
			// Aggregate causes: these can overlap in a frame. Never log each redraw.
			static DWORD reportAt = 0;
			static unsigned frames = 0, builds = 0, cameras = 0, revisions = 0, depths = 0, sizes = 0;
			static unsigned cellRefreshes = 0, targetChanges = 0, distanceChanges = 0, matrixChanges = 0, initial = 0, completedBuilds = 0;
			static float maxTargetDelta = 0, maxDistanceDelta = 0, maxMatrixDelta = 0;
			static int maxMatrixIndex = -1;
			if (VerboseLogsEnabled()) {
			if (rebuild) {
				initial += !s_key.valid;
				targetChanges += s_key.tx != cam.tx || s_key.ty != cam.ty;
				distanceChanges += s_key.dist != cam.dist;
				matrixChanges += std::memcmp(s_key.proj, cam.proj, sizeof(s_key.proj)) != 0;
				if (s_key.valid) {
					maxTargetDelta = std::max(maxTargetDelta, std::hypot(cam.tx - s_key.tx, cam.ty - s_key.ty));
					maxDistanceDelta = std::max(maxDistanceDelta, std::fabs(cam.dist - s_key.dist));
					for (int i = 0; i < 16; ++i) { const float delta = std::fabs(cam.proj[i] - s_key.proj[i]); if (delta > maxMatrixDelta) { maxMatrixDelta = delta; maxMatrixIndex = i; } }
				}
			}
			++frames;
			cellRefreshes += refreshCells;
			if (rebuild) { ++builds; cameras += !camSame; revisions += rev != s_key.rev; depths += depthChanged || heightsChanged; sizes += W != s_key.W || H != s_key.H; }
			if (!reportAt) reportAt = tickNow;
			if (tickNow - reportAt >= 5000) {
				RS_VERBOSE_LOG("surface redraw summary: interval=%lums frames=%u rebuilds=%u cameraOrProjection=%u resourceRevision=%u depthUpdate=%u outputSize=%u actual=%.0fx%.0f rev=%lld quads=%zu cellRefreshes=%u", tickNow - reportAt, frames, builds, cameras, revisions, depths, sizes, W, H, rev, s_quads.size(), cellRefreshes);
				RS_VERBOSE_LOG("surface rebuild detail: completed=%u initial=%u targetXY=%u distance=%u projection=%u maxDeltaTarget=%.9g maxDeltaDistance=%.9g maxDeltaMatrix=%.9g matrixIndex=%d target=(%.3f,%.3f,%.3f) camera=(%.3f,%.3f,%.3f) distance=%.3f; counts overlap; requests can exceed completed builds", completedBuilds, initial, targetChanges, distanceChanges, matrixChanges, maxTargetDelta, maxDistanceDelta, maxMatrixDelta, maxMatrixIndex, cam.tx, cam.ty, cam.tz, cam.px, cam.py, cam.pz, cam.dist);
				reportAt = tickNow; frames = builds = cameras = revisions = depths = sizes = 0;
				cellRefreshes = completedBuilds = initial = targetChanges = distanceChanges = matrixChanges = 0;
				maxTargetDelta = maxDistanceDelta = maxMatrixDelta = 0; maxMatrixIndex = -1;
			}

			} // optional redraw accounting

			GetMapView(mv, requestedHalf, cam.tx - pp[0], cam.ty - pp[1], ppm * 2.f * requestedHalf, haveBounds ? bnd : nullptr, refreshCells, s_coarseView);
			if (mapGeneration != MapGeneration()) { s_key.valid = false; return; }
			if (!mv.valid) {
				s_key.valid = false;
				mv.legend.clear();
				mv.playerBiome.clear();
			}
			MapSetInterest(true, cam.tx, cam.ty, std::min(cam.dist, 5000.f));
			static int lastValid = -1;
			if (lastValid != static_cast<int>(mv.valid)) { RS_VERBOSE_LOG("surface visibility: resourceMapValid=%d scanning=%d; rings independent of resource scan", mv.valid, mv.scanning); lastValid = mv.valid; }

			ImDrawList* dl = ImGui::GetBackgroundDrawList();
			if (mv.valid) { // Only resource quads depend on scan availability.
			if (rebuild) {
				if (refreshCells) {
					// Draw cached biome coverage underneath the resource quads; same terrain/visibility path.
					mv.cells.insert(mv.cells.begin(), mv.biomeCells.begin(), mv.biomeCells.end());
				}
				for (auto& swatch : mv.swatches) swatch.visible = false;
				s_quads.clear();
				struct Run { bool on = false; float x0 = 0, y = 0, s = 0, z0 = 0, z1 = 0; int n = 0; unsigned color = 0; } run;
				// the terrain height for a square: from the stored height grid, or - where that has nothing yet - straight from the newest depth capture
				// Index heights by the retained cell list. Panning or rotating changes projection,
				// while a new list or changed terrain invalidates the corresponding samples.
				struct Heights { float z[4]{}; unsigned sampled = 0; };
				static std::vector<Heights> heights;
				if (refreshCells || gridRevision != s_key.gridRevision || (gridRevision & 1u)) heights.assign(mv.cells.size(), Heights{});
				auto groundZ = [&](Heights& cache, unsigned part, float x, float y, float* z) {
					if (!(cache.sampled & (1u << part))) {
						if (!TerrainHeightRobust(x, y, &cache.z[part])) cache.z[part] = NAN;
						cache.sampled |= 1u << part;
					}
					if (std::isfinite(cache.z[part])) { *z = cache.z[part]; return true; }
					return depth && DepthSurfaceZ(*depth, x, y, cam.tz, 400.f, z);
				};
				auto flush = [&]() {
					if (!run.on) return;
					run.on = false;
					const float wx0 = mv.centerX + run.x0, wy = mv.centerY + run.y, wx1 = wx0 + run.s * run.n;
					// under the ground / behind a ridge: test the first and the last square of the run (both must be hidden)
					if (depth && DepthHidden(*depth, wx0 + run.s * 0.5f, wy + run.s * 0.5f, run.z0) && DepthHidden(*depth, wx1 - run.s * 0.5f, wy + run.s * 0.5f, run.z1)) return;
					const float zm = 0.5f * (run.z0 + run.z1);
					ImVec2 mid;
					if (!pr.Project(0.5f * (wx0 + wx1), wy + run.s * 0.5f, zm, mid)) return;
					if (mid.x < -60.f || mid.x > W + 60.f || mid.y < -60.f || mid.y > H + 60.f) return;
					SmQuad q;
					if (!pr.Project(wx0, wy, run.z0, q.p[0]) || !pr.Project(wx1, wy, run.z1, q.p[1]) || !pr.Project(wx1, wy + run.s, run.z1, q.p[2]) || !pr.Project(wx0, wy + run.s, run.z0, q.p[3])) return;
					q.col = (run.color & 0x00FFFFFF) | ((run.color >> 24) == 0x40 ? 0x40000000 : 0xAA000000);
					s_quads.push_back(q);
				};
				const float margin = 0.45f * std::max(W, H);
				for (size_t index = 0; index < mv.cells.size(); ++index) {
					const auto& c = mv.cells[index];
					const float wx = mv.centerX + c.x, wy = mv.centerY + c.y, hs = c.size * 0.5f;
					if (wx > cam.tx + half || wx + c.size < cam.tx - half || wy > cam.ty + half || wy + c.size < cam.ty - half) continue;
					ImVec2 approx;
					if (pr.Project(wx + hs, wy + hs, cam.tz, approx) &&
						(approx.x < -margin || approx.x > W + margin || approx.y < -margin || approx.y > H + margin)) continue;
					if (c.size >= 24.f) {   // big (coarse) squares are drawn as 2 x 2 pieces, each with its own height and its own visibility test, so they hug the terrain like the fine ones
						flush();
						const float s = c.size * 0.5f;
						for (int py = 0; py < 2; ++py) for (int px = 0; px < 2; ++px) {
							const float qx = wx + px * s, qy = wy + py * s;
							float qz;
								if (!groundZ(heights[index], py * 2 + px, qx + s * 0.5f, qy + s * 0.5f, &qz)) continue;
								ImVec2 mid;
								if (!pr.Project(qx + s * 0.5f, qy + s * 0.5f, qz, mid)) continue;
								if (depth && DepthHidden(*depth, qx + s * 0.5f, qy + s * 0.5f, qz)) continue;
								if (mid.x < -60.f || mid.x > W + 60.f || mid.y < -60.f || mid.y > H + 60.f) continue;
								if (c.biomeId && mid.x >= 0 && mid.x < W && mid.y >= 0 && mid.y < H)
									for (auto& b : mv.swatches) if (b.id == c.biomeId) { b.visible = true; break; }
								SmQuad q;
								if (!pr.Project(qx, qy, qz, q.p[0]) || !pr.Project(qx + s, qy, qz, q.p[1]) || !pr.Project(qx + s, qy + s, qz, q.p[2]) || !pr.Project(qx, qy + s, qz, q.p[3])) continue;
								q.col = (c.color & 0x00FFFFFF) | ((c.color >> 24) == 0x40 ? 0x40000000 : 0xAA000000);
							s_quads.push_back(q);
						}
							continue;
						}
					const int maxRun = c.size * ppm < 7.f ? 8 : 1;   // squares narrower than 7 pixels are joined, wider ones are not
					float z;
					if (!groundZ(heights[index], 0, wx + hs, wy + hs, &z)) { flush(); continue; }   // no terrain seen here yet
					if (run.on && run.s == c.size && run.y == c.y && run.color == c.color && run.n < maxRun && std::fabs(c.x - (run.x0 + run.s * run.n)) < 0.01f && std::fabs(z - run.z1) < 1.5f) {
						++run.n; run.z1 = z;
					} else {
						flush();
						run = { true, c.x, c.y, c.size, z, z, 1, c.color };
					}
				}
				flush();
				if (VerboseLogsEnabled()) ++completedBuilds;
				visibleValid = false;
				s_key.generation = mapGeneration;
				s_key.gridRevision = gridRevision;
				s_key.tz = cam.tz; s_key.coarse = s_coarseView; s_key.bounded = haveBounds;
				std::memcpy(s_key.bounds, bnd, sizeof(bnd));
				s_key.valid = true; s_key.tx = cam.tx; s_key.ty = cam.ty; s_key.dist = cam.dist; s_key.W = W; s_key.H = H; s_key.rev = rev; s_key.depth = depth; s_key.hadDepth = bool(depth); s_key.built = tickNow;
				std::memcpy(s_key.proj, cam.proj, sizeof(s_key.proj));
			}
				const auto frame = terrainFrame.fetch_add(1);
				const bool recorded = terrainDrawn.load() == frame;
				static unsigned missed = 0;
				static bool lastPreUI = false;
				static UINT lastW = 0, lastH = 0;
				if (!terrainPublished.load() || lastW != outputWidth || lastH != outputHeight || recorded) missed = 0;
				else if (lastPreUI && missed < 4) ++missed;
				lastW = outputWidth; lastH = outputHeight;
				const bool canBatch = g_fmt == DXGI_FORMAT_R8G8B8A8_UNORM && !terrainFailed.load()
					&& !s_quads.empty() && mapGeneration == MapGeneration();
				const bool preUI = canBatch && compatibleOutput && W == outputWidth && H == outputHeight
					&& originalComposite && missed < 4;
				const bool routeChanged = lastPreUI != preUI;
				lastPreUI = preUI;
				if (routeChanged) RS_VERBOSE_LOG("surface terrain route: preUI=%d output=%ux%u missed=%u", preUI, outputWidth, outputHeight, missed);
				auto publish = [&](const std::vector<SmQuad>& quads, bool changed) {
					if ((changed || routeChanged || !terrainPublished.load()) && !PublishTerrain(g_dev, quads, mapGeneration, preUI)) {
						if (!terrainFailed.exchange(true)) Log("surface map: terrain upload failed, using ImGui");
						return false;
					}
					terrainWanted = terrainPublished.load();
					return terrainWanted;
				};
				// On a first frame or isolated missed composite, wait for the next native pass.
				// Painting at Present here would briefly cover the native POIs.
				if (preUI) publish(s_quads, rebuild);
				if (!preUI && !recorded) {
					// A prompt over the map (fast travel...) is a centred box: leave that area free so the squares do not cover it.
					static std::vector<SmQuad> s_visible;
					static bool lastBlocked = false;
					const bool blocked = g_menuBlocksMap.load();
					const bool changed = !visibleValid || blocked != lastBlocked;
					if (changed) {
						// The planet card is positioned within the centered UI canvas on ultrawide.
						const float canvasWidth = std::min(W, H * (16.f / 9.f));
						const float canvasLeft = (W - canvasWidth) * 0.5f;
						const float cardLeft = canvasLeft + canvasWidth * 0.02f;
						const float cardRight = canvasLeft + canvasWidth * 0.26f;
						auto overlaps = [](const SmQuad& q, float left, float top, float right, float bottom) {
							const auto [x0, x1] = std::minmax({q.p[0].x, q.p[1].x, q.p[2].x, q.p[3].x});
							const auto [y0, y1] = std::minmax({q.p[0].y, q.p[1].y, q.p[2].y, q.p[3].y});
							return x1 >= left && x0 <= right && y1 >= top && y0 <= bottom;
						};
						s_visible.clear();
						for (const SmQuad& q : s_quads) {
							if ((q.p[0].y + q.p[1].y + q.p[2].y + q.p[3].y) * 0.25f > H * 0.90f) continue;
							if (overlaps(q, cardLeft, H * 0.04f, cardRight, H * 0.76f)) continue;
							if (blocked && overlaps(q, W * 0.29f, H * 0.27f, W * 0.71f, H * 0.62f)) continue;
							s_visible.push_back(q);
						}
						lastBlocked = blocked;
						visibleValid = true;
					}
					// The ordinary Present path keeps the card/prompt exclusions.
					// Upload the filtered batch once rather than expanding every square
					// to four ImGui vertices and six indices on every stationary frame.
					drawPresentBatch = canBatch && !preUI && !s_visible.empty() && publish(s_visible, changed);
					if (!drawPresentBatch) {
						// ImGui fallback for other formats or an unavailable batch.
						const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
						for (size_t base = 0; base < s_visible.size(); base += 8000) {   // batches keep the vertex count of one reserve small
							const size_t n = std::min<size_t>(8000, s_visible.size() - base);
							dl->PrimReserve(static_cast<int>(n) * 6, static_cast<int>(n) * 4);
							for (size_t k = 0; k < n; ++k) {
								const SmQuad& q = s_visible[base + k];
								const ImDrawIdx vi = static_cast<ImDrawIdx>(dl->_VtxCurrentIdx);
								dl->PrimWriteVtx(q.p[0], uv, q.col); dl->PrimWriteVtx(q.p[1], uv, q.col); dl->PrimWriteVtx(q.p[2], uv, q.col); dl->PrimWriteVtx(q.p[3], uv, q.col);
								dl->PrimWriteIdx(vi); dl->PrimWriteIdx(vi + 1); dl->PrimWriteIdx(vi + 2); dl->PrimWriteIdx(vi); dl->PrimWriteIdx(vi + 2); dl->PrimWriteIdx(vi + 3);
							}
						}
					}
				}

			} // resource quads

			// "if I build here": outpost-radius circle around the mouse cursor (the map centre when the cursor is not over terrain)
			float bx = cam.tx, by = cam.ty;
			const auto range = ResolveRings(g_overlayInner, g_overlayOuter);
			bool continuousView = false;
			{
				// with a prompt open the mouse belongs to the prompt: keep the last point so the "Build at the +" numbers do not change under it
				static float s_curX = 0, s_curY = 0; static bool s_curOk = false;
				static SMCamera pointCamera{};
				static int pointGeneration = -1;
				static float pointW = 0, pointH = 0;
				static DWORD pointFrame = 0;
				static int lastFrameGeneration = -1;
				const int generation = mapGeneration;
				continuousView = tickNow - pointFrame < 500 && generation == lastFrameGeneration;
				lastFrameGeneration = generation;
				const bool samePointView = s_curOk && continuousView && W == pointW && H == pointH && generation == pointGeneration && pointCamera.tx == cam.tx && pointCamera.ty == cam.ty && pointCamera.tz == cam.tz && pointCamera.dist == cam.dist && std::memcmp(pointCamera.proj, cam.proj, sizeof(cam.proj)) == 0;
				pointFrame = tickNow;
				float gx, gy;
				int pointSource = 0; // 0=map center, 1=cursor ground, 2=held during a transient miss, 3=prompt
				if (g_menuBlocksMap && samePointView) { bx = s_curX; by = s_curY; pointSource = 3; }
				else {
					if (CursorGround(cam, W, H, &gx, &gy, camSame && continuousView, depth) && (!haveBounds || (gx >= bnd[0] && gx <= bnd[2] && gy >= bnd[1] && gy <= bnd[3]))) {
						bx = gx; by = gy; pointSource = 1;
						s_curX = bx; s_curY = by; s_curOk = true; pointCamera = cam; pointGeneration = generation; pointW = W; pointH = H;
					} else if (samePointView) { bx = s_curX; by = s_curY; pointSource = 2; }
					else s_curOk = false;
				}
				static int lastPointSource = -1;
				if (pointSource != lastPointSource) { RS_VERBOSE_LOG("surface rings: pointSource=%s center=(%.1f,%.1f) planeZ=%.1f", pointSource == 1 ? "cursor-ground" : pointSource == 2 ? "held-same-view" : pointSource == 3 ? "prompt-held" : "map-center", bx, by, cam.tz); lastPointSource = pointSource; }
			}
			{
				// Keep the existing smoothed XY center for rings, coordinates and area queries.
				static bool s_have = false;
				static float s_bx = 0, s_by = 0;
				if (s_have && continuousView) {
					const float delta = std::hypot(bx - s_bx, by - s_by);
					if (delta > 0.01f && delta < 60.f) {
						bx = s_bx + (bx - s_bx) * 0.5f;
						by = s_by + (by - s_by) * 0.5f;
					}
				}
				const float radii[] = { range.primary, range.outer };
				const float ringZ = cam.tz;
				static SurfaceRing cached[2];
				static unsigned sampledRevision = 0;
				static DWORD sampledAt = 0, lastReport = 0;
				static float centerZ = NAN;
				static bool retry = false;
				const bool blocked = g_menuBlocksMap.load();
				const bool sameCenter = s_have && continuousView && bx == s_bx && by == s_by;
				const bool sameRadii = cached[0].radius == radii[0] && cached[1].radius == radii[1];
				const unsigned revision = TerrainRevision();
				const bool refresh = !sameCenter || !sameRadii || retry ||
					(revision != sampledRevision && (!sampledRevision || !camSame || tickNow - sampledAt >= 1000));
				if (!blocked && refresh) {
					// Never wait on the worker or join samples from two different grid updates.
					centerZ = NAN;
					for (int i = 0; i < 2; ++i) {
						auto& ring = cached[i];
						ring.SetRadius(radii[i]);
						if (ring.count && !(revision & 1u)) ring.Sample(bx, by);
					}
					if (!(revision & 1u)) TerrainHeightRobust(bx, by, &centerZ, true);
					retry = (revision & 1u) || TerrainRevision() != revision || MapGeneration() != mapGeneration;
					if (retry) {
						for (auto& ring : cached) ring.terrain = false;
						centerZ = NAN;
					} else {
						sampledRevision = revision;
						sampledAt = tickNow;
						if (VerboseLogsEnabled() && (!lastReport || tickNow - lastReport >= 5000)) {
							lastReport = tickNow;
							for (const auto& ring : cached) if (ring.count)
								RS_VERBOSE_LOG("surface ring terrain: radius=%.2f mode=%s supported=%d/%d spikes=%d filled=%d revision=%u",
									ring.radius, ring.terrain ? "terrain" : "flat", ring.supported, ring.count, ring.spikes, ring.terrain ? ring.filled : 0, revision);
						}
					}
				}
				unsigned drawnMask = 0;
				for (int pass = 0; !blocked && pass < 2; ++pass) {
					const int ri = MatchesBeacon(radii[0]) ? 1 - pass : pass;
					auto& ring = cached[ri];
					const float R = radii[ri];
					if (!ring.count) continue;
					if (refresh || !camSame) ring.Project(pr, bx, by, ringZ);
					for (int first = 0; first <= ring.count;) {
						int end = first;
						while (end <= ring.count && ring.valid[end]) ++end;
						if (end - first > 1) {
							dl->AddPolyline(ring.points + first, end - first, RingColor(R, 230), ImDrawFlags_None, ri == 0 ? 2.f : 1.5f);
							drawnMask |= 1u << ri;
						}
						first = end + 1;
					}
				}
				static unsigned lastMask = ~0u;
				if (drawnMask != lastMask) { RS_VERBOSE_LOG("surface rings: projectedDrawMask=%u menuBlocked=%d planeZ=%.1f cameraDistance=%.1f", drawnMask, g_menuBlocksMap.load() ? 1 : 0, ringZ, cam.dist); lastMask = drawnMask; }
				// Project the existing center onto supported ground when available.
				s_bx = bx; s_by = by; s_have = !blocked;
				ImVec2 ctr;
				if (!g_menuBlocksMap && pr.Project(bx, by, std::isfinite(centerZ) ? centerZ : ringZ, ctr)) {
					dl->AddLine(ImVec2(ctr.x - 9, ctr.y), ImVec2(ctr.x + 9, ctr.y), IM_COL32(255, 255, 255, 230), 2.f);
					dl->AddLine(ImVec2(ctr.x, ctr.y - 9), ImVec2(ctr.x, ctr.y + 9), IM_COL32(255, 255, 255, 230), 2.f);
				}
			}

			if (!mv.valid) return; // Resource legend/panel await a valid scan; rings above remain visible.

			// legend, top-right
			const float lx = W - 330.f, ly = 70.f;
			const auto extraRows = int(!mv.playerBiome.empty()) + std::count_if(mv.swatches.begin(), mv.swatches.end(), [](const auto& b) { return b.visible; });
			dl->AddRectFilled(ImVec2(lx - 10, ly - 8), ImVec2(W - 20, ly + 26.f + (mv.legend.size() + extraRows) * 20.f), IM_COL32(10, 12, 16, 200), 4.f);
			dl->AddText(ImVec2(lx, ly), IM_COL32(255, 255, 255, 230), "Nearest to you");
			float yy = ly + 22.f;
			for (const auto& e2 : mv.legend) {
				dl->AddRectFilled(ImVec2(lx, yy + 2), ImVec2(lx + 12, yy + 14), e2.color);
				char line[96];
				if (e2.nearest >= 0) snprintf(line, sizeof(line), "%-14s %6.0f m %s", e2.name.c_str(), e2.nearest, Compass(e2.bearing)); else snprintf(line, sizeof(line), "%-14s not found yet", e2.name.c_str());
				dl->AddText(ImVec2(lx + 20, yy), IM_COL32(235, 235, 235, 235), line);
				yy += 20.f;
			}
			if (!mv.playerBiome.empty()) {
				char label[256];
				snprintf(label, sizeof(label), "Player biome: %s", mv.playerBiome.c_str());
				dl->AddText(ImVec2(lx, yy), IM_COL32(235, 235, 235, 235), label);
				yy += 20.f;
			}
			for (const auto& biome : mv.swatches) if (biome.visible) {
				dl->AddRectFilled(ImVec2(lx, yy + 2), ImVec2(lx + 12, yy + 14), biome.color);
				dl->AddText(ImVec2(lx + 20, yy), IM_COL32(235, 235, 235, 235), biome.name.c_str());
				yy += 20.f;
			}
			{
				const auto& summary = GetAreaSummary(bx, by, range);
				const auto& area = summary.rows;
				static const std::string paletteHint = GetKeys().palette > 0 ? KeyName(GetKeys().palette) + " - Toggle Color Palette" : "";
				float y2 = yy + 10.f;
				dl->AddRectFilled(ImVec2(lx - 10, y2 - 6.f), ImVec2(W - 20, y2 + 68.f + (g_mapCoordinates ? 100.f : 0.f) + (std::max<size_t>(1, area.size()) + summary.hasOuter + !paletteHint.empty()) * 20.f), IM_COL32(10, 12, 16, 200), 4.f);
				char hd[96];
				snprintf(hd, sizeof(hd), "Build at the +%s", range.primary && summary.partial ? "  partial scan" : "");
				dl->AddText(ImVec2(lx, y2), IM_COL32(255, 255, 255, 230), hd);
				y2 += 22.f;
				static DWORD coordinateTick = 0;
				static int coordinateGeneration = -1;
				static float pointX = NAN, pointY = NAN, pointZ = NAN;
				static bool wasEnabled = false;
				const bool fresh = !continuousView || mapGeneration != coordinateGeneration || g_mapCoordinates != wasEnabled;
				const bool heartbeat = tickNow - coordinateTick >= 1000;
				if (fresh || pointX != bx || pointY != by || depthChanged || heightsChanged || heartbeat) {
					coordinateGeneration = mapGeneration;
					if (fresh || heartbeat) coordinateTick = tickNow;
					pointX = bx; pointY = by;
					if (!TerrainHeightRobust(bx, by, &pointZ)) pointZ = NAN;
					if (g_mapCoordinates)
						RequestMapCoordinates(bx, by, pointZ, fresh);
				}
				wasEnabled = g_mapCoordinates;
				CoordinateEstimate playerEstimate, pointEstimate;
				if (g_mapCoordinates) GetCoordinateEstimates(playerEstimate, pointEstimate);
				const float* xyz = pointEstimate.valid ? pointEstimate.xyz : nullptr;
				char selectedXY[112], selectedZ[112];
				snprintf(selectedXY, sizeof(selectedXY), "Cell XY: %.1f, %.1f m", xyz ? xyz[0] : bx, xyz ? xyz[1] : by);
				const float z = xyz ? xyz[2] : pointZ;
				if (std::isfinite(z)) snprintf(selectedZ, sizeof(selectedZ), "Cell Ground Z: %.1f m", z);
				else snprintf(selectedZ, sizeof(selectedZ), "Cell Ground Z: unavailable");
				dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), selectedXY);
				y2 += 20.f;
				dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), selectedZ);
				y2 += 20.f;
				if (g_mapCoordinates) {
					auto drawEstimate = [&](const char* role, const CoordinateEstimate& value) {
						char lat[64] = "unavailable", lon[64] = "unavailable", line[112];
						if (value.valid) { FormatGeoAngle(lat, sizeof(lat), value.latitude, true); FormatGeoAngle(lon, sizeof(lon), value.longitude, false); }
						snprintf(line, sizeof(line), "%s Lat(Y): %s", role, lat);
						dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), line); y2 += 20.f;
						snprintf(line, sizeof(line), "       Lon(X): %s", lon);
						dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), line); y2 += 20.f;
					};
					drawEstimate("Player", playerEstimate); drawEstimate("Point", pointEstimate);
					dl->AddText(ImVec2(lx, y2), IM_COL32(175, 175, 175, 230), g_coordinateDMS ? "Estimated DMS" : "Estimated radians"); y2 += 20.f;
				}
				if (area.empty()) dl->AddText(ImVec2(lx, y2), IM_COL32(200, 200, 200, 220), !range.primary ? "Area rings disabled" : summary.partial ? "No resources found yet" : "No resources found");
				bool outer = false;
				for (const auto& e3 : area) {
					if (e3.outerOnly && !outer) {
						dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), "----- Outer Radius -----");
						outer = true; y2 += 20.f;
					}
					dl->AddRectFilled(ImVec2(lx, y2 + 2), ImVec2(lx + 12, y2 + 14), e3.color);
					char l3[96];
					snprintf(l3, sizeof(l3), "%-14s %3.0f%%", e3.name.c_str(), e3.coverage * 100.f);
					dl->AddText(ImVec2(lx + 20, y2), IM_COL32(235, 235, 235, 235), l3);
					y2 += 20.f;
				}
				if (area.empty()) y2 += 20.f;
				if (!paletteHint.empty()) dl->AddText(ImVec2(lx, y2), IM_COL32(210, 210, 210, 230), paletteHint.c_str());
			}
			{   // scale bar: how far the map is zoomed (pixels per metre at the point the camera looks at)
				static const float steps[] = { 10, 25, 50, 100, 250, 500, 1000, 2000, 5000, 10000 };
				float len = steps[0];
				for (float s : steps) { len = s; if (s * ppm >= 110.f) break; }
				const float px = len * ppm;
				char lab[48];
				if (len >= 1000.f) snprintf(lab, sizeof(lab), "%.0f km", len / 1000.f); else snprintf(lab, sizeof(lab), "%.0f m", len);
				const ImVec2 ts = ImGui::CalcTextSize(lab);
				const float cx = W * 0.5f, y0 = 12.f;
				dl->AddRectFilled(ImVec2(cx - px * 0.5f - 12.f, y0 - 4.f), ImVec2(cx + px * 0.5f + 12.f, y0 + 12.f + ts.y), IM_COL32(10, 12, 16, 200), 4.f);
				const ImU32 white = IM_COL32(255, 255, 255, 235);
				dl->AddLine(ImVec2(cx - px * 0.5f, y0 + 4.f), ImVec2(cx + px * 0.5f, y0 + 4.f), white, 2.f);
				dl->AddLine(ImVec2(cx - px * 0.5f, y0), ImVec2(cx - px * 0.5f, y0 + 8.f), white, 2.f);
				dl->AddLine(ImVec2(cx + px * 0.5f, y0), ImVec2(cx + px * 0.5f, y0 + 8.f), white, 2.f);
				dl->AddText(ImVec2(cx - ts.x * 0.5f, y0 + 10.f), white, lab);
			}
		}

		void Render(IDXGISwapChain* sc)
		{
			IDXGISwapChain3* sc3 = nullptr;
			if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) return;
			const UINT idx = sc3->GetCurrentBackBufferIndex();
			sc3->Release();
			if (idx >= g_frames.size()) return;
			auto& f = g_frames[idx];

			const bool trace = VerboseLogsEnabled();
			LARGE_INTEGER start{}, ready{}, drawn{};
			if (trace) QueryPerformanceCounter(&start);
			if (!WaitFence(g_fence, f.fenceVal)) {
				g_failed = true;
				Log("overlay: frame completion unconfirmed, disabled");
				return;
			}

			if (trace) QueryPerformanceCounter(&ready);
			ImGui_ImplDX12_NewFrame();
			ImGui_ImplWin32_NewFrame();
			ImGui::NewFrame();
			DrawUI();
			ImGui::Render();
			if (trace) QueryPerformanceCounter(&drawn);

			f.alloc->Reset();
			g_cl->Reset(f.alloc, nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b.Transition.pResource = f.backbuf;
			b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
			g_cl->ResourceBarrier(1, &b);
			g_cl->OMSetRenderTargets(1, &f.rtv, FALSE, nullptr);
			if (drawPresentBatch) {
				if (const auto* batch = ReserveTerrain(g_cl, false)) {
					const auto size = ImGui::GetIO().DisplaySize;
					RecordTerrain(g_cl, *batch, static_cast<UINT>(size.x), static_cast<UINT>(size.y));
					static bool logged = false;
					if (!logged) {
						RS_VERBOSE_LOG("surface map: recorded cached Present terrain (%u quads, 1 draw)", batch->count);
						logged = true;
					}
				}
			}
			g_cl->SetDescriptorHeaps(1, &g_srvHeap);
			ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_cl);
			b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			g_cl->ResourceBarrier(1, &b);
			g_cl->Close();
			ID3D12CommandList* lists[] = { g_cl };
			g_queue.load()->ExecuteCommandLists(1, lists);
			f.fenceVal = ++g_fenceCounter;
			if (FAILED(g_queue.load()->Signal(g_fence, f.fenceVal))) {
				g_failed = true;
				Log("overlay: frame signal failed, disabled");
			}
			if (trace) {
				// CPU submission and waits only. No extra GPU operations or per-frame log I/O.
				static struct Timing {
					DWORD since = 0;
					unsigned frames = 0;
					long long wait = 0, ui = 0, submit = 0, peak = 0;
				} timings[3];
				const int view = g_smActive ? 2 : g_miniVisible ? 1 : 0;
				auto& t = timings[view];
				LARGE_INTEGER done{};
				QueryPerformanceCounter(&done);
				const DWORD now = GetTickCount();
				if (!t.frames) t.since = now;
				++t.frames;
				t.wait += ready.QuadPart - start.QuadPart;
				t.ui += drawn.QuadPart - ready.QuadPart;
				t.submit += done.QuadPart - drawn.QuadPart;
				t.peak = std::max(t.peak, done.QuadPart - start.QuadPart);
				if (now - t.since >= 5000) {
					LARGE_INTEGER freq{};
					QueryPerformanceFrequency(&freq);
					const double ms = 1000. / freq.QuadPart;
					RS_VERBOSE_LOG("overlay CPU: view=%s frames=%u meanMs(wait=%.3f ui=%.3f submit=%.3f) peakTotalMs=%.3f",
						view == 2 ? "surface" : view == 1 ? "mini" : "panel", t.frames,
						ms*t.wait/t.frames, ms*t.ui/t.frames, ms*t.submit/t.frames, ms*t.peak);
					t = {};
				}
			}
		}

		HRESULT STDMETHODCALLTYPE HookPresentImpl(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			terrainWanted = drawPresentBatch = false;
			if (g_failed) SetViewsActive(false, false);   // overlay unusable: do no background work either
			if (!g_failed && g_queue) {
				if (!g_init) {
					g_init = InitImGui(sc);
					if (!g_init) { g_failed = true; Log("overlay: init failed, overlay disabled"); }
				}
				if (g_init) {
					EnsureInputThread();
					// Observe scanner events even when every view is hidden.
					__try { UpdateMenus(); }
					__except (EXCEPTION_EXECUTE_HANDLER) {
						g_failed = true;
						InvalidateTerrain();
						Log("overlay: exception while polling menus, disabled");
						return oPresent(sc, sync, flags);
					}
					const Keys& k = GetKeys();
					int act[kPadActionCount];   // presses since the last frame (keyboard and, where it is allowed, controller)
					const bool smOpenNow = SurfaceMapOpen();
					if (!smOpenNow || !g_smEnabled) DepthClose(); // DrawUI can be skipped when all views are hidden
					const bool padGameplay = k.pad.enabled && !smOpenNow && !g_menuBlocksGame && (g_scannerActive || !k.pad.requireScanner);   // LT / RT also fire weapons: only while scanning
					for (int i = 0; i < kPadActionCount; ++i) {
						act[i] = g_actKey[i].exchange(0);
						const int p = PadTake(static_cast<PadAction>(i));
						if (padGameplay) act[i] += p;
					}
					PadSurfaceActive(smOpenNow && !g_menuBlocksMap);   // the Surface Map button only works with the map open and no prompt over it
					for (int taps = PadSurfaceTakeTaps(); taps > 0; --taps) MapCycleFilter();   // a tap of the button cycles the resource
					if (smOpenNow) { if (!MenuUiMapButtonLive()) for (int n = PadSurfaceTakeDone(); n > 0; --n) g_smEnabled = !g_smEnabled; }   // the panel key held switches the squares on the Surface Map (through the game button; without it, here)
					else if (act[kPadPanel] & 1) g_panelOn = !g_panelOn;
					if (act[kPadMiniMap] & 1) g_miniVisible = !g_miniVisible;
					if (g_featurePress[0].exchange(0) & 1) {
						if (smOpenNow) { g_mapCoordinates = !g_mapCoordinates; SetCoordinateDisplayEnabled(g_mapCoordinates); }
					}
					if (g_featurePress[1].exchange(0) & 1) SetUseGameResourceColors(!UseGameResourceColors());
					if (g_featurePress[2].exchange(0) & 1) SetBiomeOverlay(!BiomeOverlayEnabled());
					const bool needRender = g_panelOn || g_miniVisible || (g_smEnabled && smOpenNow);
					if (!needRender || (!g_smEnabled && smOpenNow)) {
						// nothing to show (also: Surface Map open with its overlay toggled off): no drawing, no scanning, no depth readback
						SetViewsActive(false, false);
						MapSetInterest(false, 0, 0, 0);
					} else {
						const bool zoomOk = g_miniVisible && !g_smActive;   // +/- only act on the mini map
						for (int i = act[kPadZoomIn]; i > 0; --i) if (zoomOk) g_zoomMini = std::max(60.f, MiniMapHalfWidth() * 0.8f);        // zoom in
						for (int i = act[kPadZoomOut]; i > 0; --i) if (zoomOk) g_zoomMini = std::min(600.f, MiniMapHalfWidth() * 1.25f);   // zoom out
						for (int i = act[kPadCycle]; i > 0; --i) MapCycleFilter();
						if (!g_smActive && g_panelOn) Update(g_snap);   // only the outpost panel needs the snapshot
						__try { Render(sc); } __except (EXCEPTION_EXECUTE_HANDLER) { g_failed = true; Log("overlay: exception while rendering, disabled"); }
					}
					SaveSettingsIfChanged();   // remember the open views for the next start / hot reload
				}
			}
			if ((!terrainWanted || g_failed) && terrainPublished.load()) InvalidateTerrain();
			return oPresent(sc, sync, flags);
		}

		// (kept separate from HookPresentImpl: a function with __try cannot also hold an object with a destructor)
		HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags)
		{
			InFlight inflight;
			if (g_stopping) return oPresent(sc, sync, flags);
			return HookPresentImpl(sc, sync, flags);
		}

		void STDMETHODCALLTYPE HookExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l)
		{
			InFlight inflight;
			if (g_stopping) { oExec(q, n, l); return; }
			if (!g_queue && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
				ID3D12CommandQueue* expected = nullptr;
				q->AddRef();
				if (g_queue.compare_exchange_strong(expected, q)) Log("overlay: captured direct queue %p", (void*)q);
				else q->Release();
			}
			if (!terrainPending.load()) { oExec(q, n, l); return; }
			TerrainSubmissions submitted{};
			MatchTerrainLists(submitted, n, l);
			oExec(q, n, l);
			TerrainSubmitted(q, submitted);
		}

		HRESULT STDMETHODCALLTYPE HookResize(IDXGISwapChain* sc, UINT bc, UINT w, UINT h, DXGI_FORMAT fmt, UINT fl)
		{
			InFlight inflight;
			if (g_stopping) return oResize(sc, bc, w, h, fmt, fl);
			InvalidateTerrain();
			if (g_init) {
				if (!WaitIdle()) {
					Log("overlay: resize deferred, direct queue completion unconfirmed");
					return DXGI_ERROR_INVALID_CALL;
				}
				ReleaseFrames();
			}
			DepthBeginResize();
			HRESULT hr = oResize(sc, bc, w, h, fmt, fl);
			if (g_init && SUCCEEDED(hr)) {
				IDXGISwapChain3* sc3 = nullptr;
				if (SUCCEEDED(sc->QueryInterface(IID_PPV_ARGS(&sc3)))) {
					DXGI_SWAP_CHAIN_DESC d{};
					sc3->GetDesc(&d);
					RECT client{};
					if (g_hwnd) GetClientRect(g_hwnd, &client);
					Log("overlay: resize probe %s; swapchain %ux%u, client %ldx%ld", ResolutionProbeLabel(d.BufferDesc.Width, d.BufferDesc.Height), d.BufferDesc.Width, d.BufferDesc.Height, client.right - client.left, client.bottom - client.top);
					if (d.BufferDesc.Format != g_fmt) { g_failed = true; Log("overlay: output format changed, disabled"); }
					else if (d.BufferCount != g_rtvHeap->GetDesc().NumDescriptors) { g_failed = true; Log("overlay: buffer count changed, disabled"); }
					else if (!CreateFrames(sc3, d.BufferCount)) { g_failed = true; Log("overlay: recreate frames failed, disabled"); ReleaseFrames(); }
					else CheckOutput(g_frames[0].backbuf->GetDesc());
					sc3->Release();
				}
			}
			return hr;
		}

		LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
	}

	void QueueMapFeature(MapFeature feature) { ++g_featurePress[static_cast<int>(feature)]; }
	bool OverlaySurfaceOn() { return g_smEnabled.load(); }
	void OverlayToggleSurface() { g_smEnabled = !g_smEnabled.load(); }
	bool OverlayMapPromptOpen() { return g_menuBlocksMap.load(); }

	bool OverlayStop()
	{
		g_inputStop = true;
		if (g_inputThread) { if (g_inputThread->joinable()) g_inputThread->join(); delete g_inputThread; g_inputThread = nullptr; }
		PadStop();   // after the input thread, which polls the pad
		if (g_init) {
			// The depth copy uses this same queue. A new, confirmed signal
			// covers even a copy whose own Signal failed after submission.
			if (!WaitIdle()) return false;
			for (const auto& slot : terrainPool)
				if (slot.busy || (slot.value && !WaitFence(slot.fence.Get(), slot.value))) return false;
			ImGui_ImplDX12_Shutdown();
			ImGui_ImplWin32_Shutdown();
			ImGui::DestroyContext();
		}
		InvalidateTerrain();
		for (auto& slot : terrainPool) slot = {};
		terrainPipeline.Reset();
		terrainRoot.Reset();
		CleanupInit();   // frames, command list, fence, heaps, device reference
		g_init = false;
		if (auto* queue = g_queue.exchange(nullptr)) queue->Release();
		return true;
	}

	bool InstallOverlay()
	{
		LoadKeys();
		LoadSettings();
		// Build a throw-away device/queue/swapchain just to read the vtables.
		WNDCLASSEXW wc{ sizeof(wc), CS_CLASSDC, DummyProc, 0, 0, GetModuleHandleW(nullptr), nullptr, nullptr, nullptr, nullptr, L"RS_Dummy", nullptr };
		RegisterClassExW(&wc);
		HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 100, 100, nullptr, nullptr, wc.hInstance, nullptr);

		ID3D12Device* dev = nullptr;
		ID3D12CommandQueue* q = nullptr;
		IDXGIFactory4* fac = nullptr;
		IDXGISwapChain1* sc1 = nullptr;
		bool ok = false;
		do {
			if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) break;
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))) break;
			if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) break;
			DXGI_SWAP_CHAIN_DESC1 sd{};
			sd.BufferCount = 2;
			sd.Width = 100; sd.Height = 100;
			sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			sd.SampleDesc.Count = 1;
			if (FAILED(fac->CreateSwapChainForHwnd(q, hwnd, &sd, nullptr, nullptr, &sc1))) break;

			void** scvt = *reinterpret_cast<void***>(sc1);
			void** qvt = *reinterpret_cast<void***>(q);
			void* presentAddr = scvt[8];
			void* resizeAddr = scvt[13];
			void* execAddr = qvt[10];

			if (MH_Initialize() != MH_OK) break;
			if (MH_CreateHook(presentAddr, reinterpret_cast<void*>(&HookPresent), reinterpret_cast<void**>(&oPresent)) != MH_OK) break;
			if (MH_CreateHook(resizeAddr, reinterpret_cast<void*>(&HookResize), reinterpret_cast<void**>(&oResize)) != MH_OK) break;
			if (MH_CreateHook(execAddr, reinterpret_cast<void*>(&HookExec), reinterpret_cast<void**>(&oExec)) != MH_OK) break;
			{
				auto pass = reinterpret_cast<void*>(addr::Resolve(addr::ScaleformComposite));
				findPassResource = reinterpret_cast<FindPassResourceFn>(addr::Resolve(addr::FindPassResource));
				const bool hooked = pass && findPassResource && addr::Resolve(addr::RenderGraphContext) && MH_CreateHook(pass, reinterpret_cast<void*>(&HookComposite),
					reinterpret_cast<void**>(&originalComposite)) == MH_OK;
				if (!hooked) originalComposite = nullptr;
				Log("surface composite: native pass hook %s", hooked ? "installed" : "unavailable");
			}
			if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) break;
			ok = true;
		} while (false);

		if (sc1) sc1->Release();
		if (fac) fac->Release();
		if (q) q->Release();
		if (dev) dev->Release();
		DestroyWindow(hwnd);
		UnregisterClassW(wc.lpszClassName, wc.hInstance);
		Log("overlay: hooks %s", ok ? "installed" : "FAILED");
		return ok;
	}
}
