// SPDX-License-Identifier: GPL-3.0-or-later
// Direct3D 10 (and 10.1 with "1"): a window, a triangle, its pixels read back, then frames: d3d10.exe [SECONDS] [1]
#define COBJMACROS
#include <windows.h>
#include <d3d10_1.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include "crash.h"
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b) { return DefWindowProcA(w, m, a, b); }
static double now(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (double)c.QuadPart / f.QuadPart; }
#define TRY(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("line %d: %08lx\n", __LINE__, h_); return 1; } } while (0)

static ID3D10Blob *compile(const char *source, const char *profile)
{
	ID3D10Blob *code = NULL, *why = NULL;
	if (FAILED(D3DCompile(source, strlen(source), NULL, NULL, NULL, "main", profile, 0, 0, &code, &why))) printf("no %s\n", profile);
	return code;
}

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 3, one = argc > 2, W = 640, H = 480;
	setvbuf(stdout, NULL, _IONBF, 0);
	SAY_CRASHES(); WATCH();
	WNDCLASSA wc = { .lpfnWndProc = proc, .hInstance = GetModuleHandle(NULL), .lpszClassName = "lxd3d10" };
	RegisterClassA(&wc);
	RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND w = CreateWindowA("lxd3d10", "Direct3D 10", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
	DXGI_SWAP_CHAIN_DESC sd = { .BufferDesc = { .Width = W, .Height = H, .Format = DXGI_FORMAT_B8G8R8A8_UNORM }, .SampleDesc = { 1, 0 },
		.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 1, .OutputWindow = w, .Windowed = TRUE };
	IDXGISwapChain *sc; ID3D10Device *d; IDXGIDevice *xd; IDXGIAdapter *ad; DXGI_ADAPTER_DESC desc;
	HRESULT (WINAPI *create1)(IDXGIAdapter *, D3D10_DRIVER_TYPE, HMODULE, UINT, D3D10_FEATURE_LEVEL1, UINT, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **, ID3D10Device1 **) = (void *)GetProcAddress(LoadLibraryA("d3d10_1.dll"), "D3D10CreateDeviceAndSwapChain1");
	if (one) TRY(create1(NULL, D3D10_DRIVER_TYPE_HARDWARE, NULL, 0, D3D10_FEATURE_LEVEL_10_1, D3D10_1_SDK_VERSION, &sd, &sc, (ID3D10Device1 **)&d));
	else TRY(D3D10CreateDeviceAndSwapChain(NULL, D3D10_DRIVER_TYPE_HARDWARE, NULL, 0, D3D10_SDK_VERSION, &sd, &sc, &d));
	TRY(ID3D10Device_QueryInterface(d, &IID_IDXGIDevice, (void **)&xd)); TRY(IDXGIDevice_GetAdapter(xd, &ad)); TRY(IDXGIAdapter_GetDesc(ad, &desc));
	printf("Direct3D 10%s, \"%ls\"\n", one ? ".1" : "", desc.Description);
	ID3D10Blob *vsc = compile("float4 main(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0.5, 1); }", "vs_4_0");
	ID3D10Blob *psc = compile("float4 main(float4 p : SV_Position) : SV_Target { return p.x < 320 ? float4(1, 0, 0, 1) : float4(0, 0, 1, 1); }", "ps_4_0");
	if (!vsc || !psc) return 1;
	ID3D10VertexShader *vs; ID3D10PixelShader *ps; ID3D10Texture2D *back, *copy; ID3D10RenderTargetView *target;
	TRY(ID3D10Device_CreateVertexShader(d, ID3D10Blob_GetBufferPointer(vsc), ID3D10Blob_GetBufferSize(vsc), &vs));
	TRY(ID3D10Device_CreatePixelShader(d, ID3D10Blob_GetBufferPointer(psc), ID3D10Blob_GetBufferSize(psc), &ps));
	TRY(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D10Texture2D, (void **)&back));
	TRY(ID3D10Device_CreateRenderTargetView(d, (ID3D10Resource *)back, NULL, &target));
	D3D10_TEXTURE2D_DESC cd; ID3D10Texture2D_GetDesc(back, &cd);
	cd.Usage = D3D10_USAGE_STAGING; cd.BindFlags = 0; cd.CPUAccessFlags = D3D10_CPU_ACCESS_READ; cd.MiscFlags = 0;
	TRY(ID3D10Device_CreateTexture2D(d, &cd, NULL, &copy));
	D3D10_VIEWPORT vp = { 0, 0, W, H, 0, 1 }; float black[4] = { 0, 0, 0, 1 };
	ID3D10Device_VSSetShader(d, vs); ID3D10Device_PSSetShader(d, ps); ID3D10Device_RSSetViewports(d, 1, &vp);
	ID3D10Device_IASetPrimitiveTopology(d, D3D10_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
#define DRAW() do { ID3D10Device_OMSetRenderTargets(d, 1, &target, NULL); ID3D10Device_ClearRenderTargetView(d, target, black); ID3D10Device_Draw(d, 3, 0); } while (0)
	DRAW();
	ID3D10Device_CopyResource(d, (ID3D10Resource *)copy, (ID3D10Resource *)back);
	D3D10_MAPPED_TEXTURE2D m; int wrong = 0, n = 0;
	TRY(ID3D10Texture2D_Map(copy, 0, D3D10_MAP_READ, 0, &m));
	for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) wrong += (((DWORD *)((char *)m.pData + y * m.RowPitch))[x] & 0xffffff) != (x < 320 ? 0xff0000 : 0xff);
	ID3D10Texture2D_Unmap(copy, 0);
	printf("%d of %d pixels wrong\n", wrong, W * H);
	double t0 = now();
	while (now() - t0 < seconds) {
		MSG msg; while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg);
		DRAW(); TRY(IDXGISwapChain_Present(sc, 0, 0)); lively++; n++;
	}
	printf("%.0f frames a second\n", n / (now() - t0));
	Sleep(50);
	COLORREF is = GetPixel(GetDC(w), 9, 9);
	if (is != CLR_INVALID && is != RGB(255, 0, 0)) { printf("the window's corner is %06lx\n", is); wrong++; }
	puts(wrong ? "WRONG" : "ok");
	return wrong != 0;
}
