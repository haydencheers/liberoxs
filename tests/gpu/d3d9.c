// SPDX-License-Identifier: GPL-3.0-or-later
// Direct3D 9 with shaders, a texture and a vertex buffer: d3d9.exe [SECONDS] [WIDTH HEIGHT] [TRIANGLES]
// The picture is read back and compared; then frames a second, without waiting for the screen.
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include "crash.h"
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b) { return DefWindowProcA(w, m, a, b); }
static double now(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (double)c.QuadPart / f.QuadPart; }
#define TRY(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("line %d: %08lx\n", __LINE__, h_); return 1; } } while (0)

static ID3DBlob *compile(const char *source, const char *profile)
{
	ID3DBlob *code = NULL, *why = NULL;
	HRESULT h = D3DCompile(source, strlen(source), NULL, NULL, NULL, "main", profile, 0, 0, &code, &why);
	if (FAILED(h)) printf("the %s shader did not compile: %08lx %s\n", profile, h, why ? (char *)ID3D10Blob_GetBufferPointer(why) : "");
	return code;
}

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 3, W = argc > 3 ? atoi(argv[2]) : 640, H = argc > 3 ? atoi(argv[3]) : 480, N = argc > 4 ? atoi(argv[4]) : 300;
	setvbuf(stdout, NULL, _IONBF, 0);
	SAY_CRASHES(); WATCH();
	WNDCLASSA wc = { .lpfnWndProc = proc, .hInstance = GetModuleHandle(NULL), .lpszClassName = "lxd3d9" };
	RegisterClassA(&wc);
	RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND w = CreateWindowA("lxd3d9", "Direct3D 9", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
	GetClientRect(w, &r); W = r.right; H = r.bottom;
	double t = now();
	IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
	if (!d3d) { puts("no Direct3D 9"); return 1; }
	D3DADAPTER_IDENTIFIER9 id; D3DCAPS9 caps;
	TRY(IDirect3D9_GetAdapterIdentifier(d3d, 0, 0, &id));
	D3DPRESENT_PARAMETERS pp = { .BackBufferWidth = W, .BackBufferHeight = H, .BackBufferFormat = D3DFMT_X8R8G8B8, .SwapEffect = D3DSWAPEFFECT_DISCARD,
		.hDeviceWindow = w, .Windowed = TRUE, .EnableAutoDepthStencil = TRUE, .AutoDepthStencilFormat = D3DFMT_D24S8, .PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE };
	IDirect3DDevice9 *d;
	TRY(IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &d));
	TRY(IDirect3DDevice9_GetDeviceCaps(d, &caps));
	printf("Direct3D 9, \"%s\" (%s), shaders %lu.%lu and %lu.%lu, ready after %.0f ms\n", id.Description, id.Driver,
		D3DSHADER_VERSION_MAJOR(caps.VertexShaderVersion), D3DSHADER_VERSION_MINOR(caps.VertexShaderVersion),
		D3DSHADER_VERSION_MAJOR(caps.PixelShaderVersion), D3DSHADER_VERSION_MINOR(caps.PixelShaderVersion), (now() - t) * 1e3);

	ID3DBlob *vsc = compile("void main(float2 p : POSITION, out float4 o : POSITION, out float2 t : TEXCOORD0) { o = float4(p, 0.5, 1); t = float2(p.x, -p.y) * 0.5 + 0.5; }", "vs_2_0");
	ID3DBlob *psc = compile("sampler s : register(s0); float4 main(float2 t : TEXCOORD0) : COLOR { return tex2D(s, t); }", "ps_2_0");
	if (!vsc || !psc) return 1;
	IDirect3DVertexShader9 *vs; IDirect3DPixelShader9 *ps;
	TRY(IDirect3DDevice9_CreateVertexShader(d, ID3D10Blob_GetBufferPointer(vsc), &vs));
	TRY(IDirect3DDevice9_CreatePixelShader(d, ID3D10Blob_GetBufferPointer(psc), &ps));

	const DWORD colour[4] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffffff };	// from the top: red, green; blue, white
	IDirect3DTexture9 *tex; D3DLOCKED_RECT l;
	TRY(IDirect3DDevice9_CreateTexture(d, 2, 2, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &tex, NULL));
	TRY(IDirect3DTexture9_LockRect(tex, 0, &l, NULL, 0));
	for (int i = 0; i < 4; i++) ((DWORD *)((char *)l.pBits + (i / 2) * l.Pitch))[i & 1] = 0xff000000 | colour[i];
	IDirect3DTexture9_UnlockRect(tex, 0);

	IDirect3DVertexBuffer9 *vb; float *v;	// N triangles; each pair is a strip of the window from top to bottom
	TRY(IDirect3DDevice9_CreateVertexBuffer(d, N * 6 * sizeof *v, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &vb, NULL));
	TRY(IDirect3DVertexBuffer9_Lock(vb, 0, 0, (void **)&v, 0));
	for (int i = 0; i < N; i++) {
		float x0 = -1 + 2.f * (i / 2) / ((N + 1) / 2), x1 = -1 + 2.f * (i / 2 + 1) / ((N + 1) / 2), *q = v + i * 6;
		if (i & 1) q[0] = x1, q[1] = -1, q[2] = x1, q[3] = 1, q[4] = x0, q[5] = 1; else q[0] = x0, q[1] = -1, q[2] = x1, q[3] = -1, q[4] = x0, q[5] = 1;
	}
	IDirect3DVertexBuffer9_Unlock(vb);
	D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	IDirect3DVertexDeclaration9 *decl;
	TRY(IDirect3DDevice9_CreateVertexDeclaration(d, el, &decl));
	IDirect3DDevice9_SetVertexDeclaration(d, decl);
	IDirect3DDevice9_SetStreamSource(d, 0, vb, 0, 2 * sizeof *v);
	IDirect3DDevice9_SetVertexShader(d, vs); IDirect3DDevice9_SetPixelShader(d, ps);
	IDirect3DDevice9_SetTexture(d, 0, (IDirect3DBaseTexture9 *)tex);
	IDirect3DDevice9_SetSamplerState(d, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT); IDirect3DDevice9_SetSamplerState(d, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
	IDirect3DDevice9_SetRenderState(d, D3DRS_CULLMODE, D3DCULL_NONE);
	IDirect3DDevice9_SetRenderState(d, D3DRS_ZENABLE, FALSE);

	IDirect3DSurface9 *back, *copy;
	TRY(IDirect3DDevice9_GetBackBuffer(d, 0, 0, D3DBACKBUFFER_TYPE_MONO, &back));
	TRY(IDirect3DDevice9_CreateOffscreenPlainSurface(d, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, NULL));
#define DRAW() do { IDirect3DDevice9_Clear(d, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0, 1, 0); IDirect3DDevice9_BeginScene(d); \
		IDirect3DDevice9_DrawPrimitive(d, D3DPT_TRIANGLELIST, 0, N); IDirect3DDevice9_EndScene(d); } while (0)
	DRAW();
	int wrong = 0, n = 0;
	TRY(IDirect3DDevice9_GetRenderTargetData(d, back, copy));
	TRY(IDirect3DSurface9_LockRect(copy, &l, NULL, D3DLOCK_READONLY));
	for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)	// half a pixel off at the middle is Direct3D 9's way
		if (abs(x - W / 2) > 1 && abs(y - H / 2) > 1) wrong += (((DWORD *)((char *)l.pBits + y * l.Pitch))[x] & 0xffffff) != colour[(y >= H / 2) * 2 + (x >= W / 2)];
	IDirect3DSurface9_UnlockRect(copy);
	printf("%d of %d pixels wrong\n", wrong, W * H);
	double t0 = t = now(), worst = 0;
	while (now() - t0 < seconds) {
		MSG m; while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m);
		DRAW();
		HRESULT h = IDirect3DDevice9_Present(d, NULL, NULL, NULL, NULL);
		lively++;
		if (n == 0) printf("first frame shown: %08lx\n", h);
		double e = now(); if (n++ > 5 && e - t > worst) worst = e - t; t = e;
	}
	printf("%dx%d, %d triangles: %.0f frames a second, worst %.0f ms\n", W, H, N, n / (now() - t0), worst * 1e3);
	Sleep(50);
	HDC dc = GetDC(w);
	COLORREF want[4] = { RGB(255, 0, 0), RGB(0, 255, 0), RGB(0, 0, 255), RGB(255, 255, 255) };
	for (int i = 0; i < 4; i++) {
		COLORREF is = GetPixel(dc, i & 1 ? W - 9 : 9, i & 2 ? H - 9 : 9);
		if (is != CLR_INVALID && is != want[i]) { printf("the window's corner %d is %06lx, not %06lx\n", i, is, want[i]); wrong++; }
	}
	IDirect3DDevice9_Release(d); IDirect3D9_Release(d3d); puts("ok");
	return wrong ? 1 : 0;
}
