// SPDX-License-Identifier: GPL-3.0-or-later
// How a program made with Chromium paints without a GPU: a software Direct3D 11 device, a swap chain for DirectComposition at the root of a layered
// window of nothing, which lies over the program's own. Its picture must be in the window. DirectComposition with a Direct3D device is refused.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <stdio.h>
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000
#endif
#define TRY(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("line %d: %08lx\n", __LINE__, (unsigned long)h_); return 1; } } while (0)
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b) { return DefWindowProcA(w, m, a, b); }
static void turn() { MSG m; while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m); }

int main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	WNDCLASSA wc = {}; wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandle(NULL); wc.lpszClassName = "lxswcomp"; RegisterClassA(&wc);
	HWND own = CreateWindowExA(0, "lxswcomp", "software", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VISIBLE, 60, 60, 500, 400, 0, 0, wc.hInstance, 0);
	HWND child = CreateWindowExA(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOPARENTNOTIFY | WS_EX_NOREDIRECTIONBITMAP, "lxswcomp", "", WS_CHILD | WS_DISABLED | WS_VISIBLE, 0, 0, 480, 360, own, 0, wc.hInstance, 0);
	turn();
	IDXGIFactory2 *factory; ID3D11Device *device; ID3D11DeviceContext *context;
	TRY(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
	TRY(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_SINGLETHREADED, NULL, 0, D3D11_SDK_VERSION, &device, NULL, &context));
	int wrong = 0;
	IDXGIDevice *dxgi; TRY(device->QueryInterface(IID_PPV_ARGS(&dxgi)));
	IDCompositionDevice *comp = NULL;
	HRESULT with = DCompositionCreateDevice(dxgi, IID_PPV_ARGS(&comp));
	printf("DirectComposition for a Direct3D device: %08lx\n", (unsigned long)with); wrong += SUCCEEDED(with);
	comp = NULL; TRY(DCompositionCreateDevice(NULL, IID_PPV_ARGS(&comp)));
	IDCompositionTarget *target; IDCompositionVisual *root; IDXGISwapChain1 *chain;
	TRY(comp->CreateTargetForHwnd(child, TRUE, &target)); TRY(comp->CreateVisual(&root)); TRY(target->SetRoot(root));
	DXGI_SWAP_CHAIN_DESC1 desc = {}; desc.Width = 480; desc.Height = 360; desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; desc.SampleDesc.Count = 1; desc.BufferCount = 2;
	desc.Scaling = DXGI_SCALING_STRETCH; desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL; desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
	TRY(factory->CreateSwapChainForComposition(device, &desc, NULL, &chain)); TRY(root->SetContent(chain)); TRY(comp->Commit());
	D3D11_TEXTURE2D_DESC td = {}; td.Width = 480; td.Height = 360; td.MipLevels = td.ArraySize = 1; td.Format = desc.Format; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_STAGING; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
	ID3D11Texture2D *memory; TRY(device->CreateTexture2D(&td, NULL, &memory));
	const DWORD colours[] = { 0xffff8000, 0xff0080ff };	// the second picture changes a part only
	for (int i = 0; i < 2; i++) {
		RECT part = { i ? 240 : 0, 0, 480, 360 };
		D3D11_MAPPED_SUBRESOURCE m; TRY(context->Map(memory, 0, D3D11_MAP_READ_WRITE, 0, &m));
		for (int y = 0; y < 360; y++) for (int x = part.left; x < 480; x++) ((DWORD *)((char *)m.pData + y * m.RowPitch))[x] = colours[i];
		context->Unmap(memory, 0);
		ID3D11Texture2D *back; TRY(chain->GetBuffer(0, IID_PPV_ARGS(&back)));
		D3D11_BOX box = { (UINT)part.left, 0, 0, 480, 360, 1 }; context->CopySubresourceRegion(back, 0, part.left, 0, 0, memory, 0, &box); back->Release();
		DXGI_PRESENT_PARAMETERS p = {}; p.DirtyRectsCount = 1; p.pDirtyRects = &part;
		TRY(chain->Present1(0, 0, &p)); turn();
	}
	Sleep(200);
	POINT a = { 100, 100 }, b = { 400, 100 }; ClientToScreen(own, &a); ClientToScreen(own, &b);
	HDC screen = GetDC(NULL); COLORREF left = GetPixel(screen, a.x, a.y), right = GetPixel(screen, b.x, b.y);
	printf("the window shows %06lx and %06lx\n", left, right);
	wrong += left != RGB(255, 128, 0) || right != RGB(0, 128, 255);
	puts(wrong ? "WRONG" : "ok"); return wrong != 0;
}
