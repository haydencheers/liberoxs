// SPDX-License-Identifier: GPL-3.0-or-later
// Direct3D 11 as games use it: a geometry shader, a wireframe, a compute shader, then frames: d3d11gpu.exe [SECONDS] [WIDTH HEIGHT] [TRIANGLES]
// Ends with 1 if a pixel is wrong.
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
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

// may a thread with a browser helper's rights (page = 0) or a page's (1) open the GPU's device? -1: there is no such device, or the rights could not be made
static int opens(int page)
{
	HANDLE self, limited, borrowed, gpu = CreateFileA("\\\\.\\LxGpu", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	if (gpu == INVALID_HANDLE_VALUE) return -1;
	CloseHandle(gpu);
	static const WELL_KNOWN_SID_TYPE kinds[] = { WinBuiltinUsersSid, WinWorldSid, WinRestrictedCodeSid, WinNullSid, WinAuthenticatedUserSid, WinBuiltinAdministratorsSid, WinLowLabelSid };
	BYTE sids[7][SECURITY_MAX_SID_SIZE]; SID_AND_ATTRIBUTES list[7] = { 0 };
	for (int i = 0; i < 7; i++) { DWORD size = sizeof sids[i]; if (!CreateWellKnownSid(kinds[i], NULL, sids[i], &size)) return -1; list[i].Sid = sids[i]; }
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &self) ||
	    !CreateRestrictedToken(self, DISABLE_MAX_PRIVILEGE, 2, list + 4, 0, NULL, page ? 1 : 3, page ? list + 3 : list, &limited)) return -1;
	TOKEN_MANDATORY_LABEL low = { { sids[6], SE_GROUP_INTEGRITY } };
	if (!SetTokenInformation(limited, TokenIntegrityLevel, &low, sizeof low + GetLengthSid(sids[6])) ||
	    !DuplicateTokenEx(limited, TOKEN_ALL_ACCESS, NULL, SecurityImpersonation, TokenImpersonation, &borrowed) || !SetThreadToken(NULL, borrowed)) return -1;
	gpu = CreateFileA("\\\\.\\LxGpu", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	RevertToSelf();
	if (gpu == INVALID_HANDLE_VALUE) return 0;
	CloseHandle(gpu); return 1;
}

// another program's window, red, in front of the picture until it is ended
static LRESULT CALLBACK red(HWND w, UINT m, WPARAM a, LPARAM b)
{
	if (m != WM_ERASEBKGND) return DefWindowProcA(w, m, a, b);
	RECT r; GetClientRect(w, &r); HBRUSH brush = CreateSolidBrush(RGB(255, 0, 0)); FillRect((HDC)a, &r, brush); DeleteObject(brush); return 1;
}
static int cover(void)
{
	WNDCLASSA wc = { .lpfnWndProc = red, .hInstance = GetModuleHandle(NULL), .lpszClassName = "lxcover" }; RegisterClassA(&wc);
	CreateWindowExA(WS_EX_TOPMOST, "lxcover", "", WS_POPUP | WS_VISIBLE, 200, 200, 200, 200, 0, 0, wc.hInstance, 0);
	SetTimer(NULL, 1, 15000, NULL);
	MSG msg; while (GetMessage(&msg, NULL, 0, 0) && msg.message != WM_TIMER) DispatchMessage(&msg);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2 && !strcmp(argv[1], "cover")) return cover();
	int seconds = argc > 1 ? atoi(argv[1]) : 3, W = argc > 3 ? atoi(argv[2]) : 640, H = argc > 3 ? atoi(argv[3]) : 480, N = argc > 4 ? atoi(argv[4]) : 300;
	setvbuf(stdout, NULL, _IONBF, 0);
	SAY_CRASHES(); WATCH();
	WNDCLASSA wc = { .lpfnWndProc = proc, .hInstance = GetModuleHandle(NULL), .lpszClassName = "lxd3d11" };
	RegisterClassA(&wc);
	RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND w = CreateWindowA("lxd3d11", "Direct3D 11", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
	GetClientRect(w, &r); W = r.right; H = r.bottom;
	double t = now();
	DXGI_SWAP_CHAIN_DESC sd = { .BufferDesc = { .Width = W, .Height = H, .Format = DXGI_FORMAT_B8G8R8A8_UNORM }, .SampleDesc = { 1, 0 },
		.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 1, .OutputWindow = w, .Windowed = TRUE };
	IDXGISwapChain *sc; ID3D11Device *d; ID3D11DeviceContext *c; D3D_FEATURE_LEVEL level;
	TRY(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &sd, &sc, &d, &level, &c));
	IDXGIDevice *xd; IDXGIAdapter *ad; DXGI_ADAPTER_DESC desc;
	TRY(ID3D11Device_QueryInterface(d, &IID_IDXGIDevice, (void **)&xd));
	TRY(IDXGIDevice_GetAdapter(xd, &ad)); TRY(IDXGIAdapter_GetDesc(ad, &desc));
	printf("Direct3D 11, \"%ls\", feature level %x, ready after %.0f ms\n", desc.Description, level, (now() - t) * 1e3);

	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0); MODULEENTRY32 me = { sizeof me };	// which driver does the work
	for (BOOL more = Module32First(snap, &me); more; more = Module32Next(snap, &me))
		if (strstr(me.szModule, "d3d10") || strstr(me.szModule, "gallium") || strstr(me.szModule, "softgpu") || strstr(me.szModule, "vulkan") || strstr(me.szModule, "d3d12"))
			printf("  with %s\n", me.szExePath);
	CloseHandle(snap);
	ID3DBlob *vsc = compile("struct O { float4 p : SV_Position; float2 t : TEXCOORD0; }; O main(float2 p : POSITION) { O o; o.p = float4(p * 0.5, 0.5, 1); o.t = float2(p.x, -p.y) * 0.5 + 0.5; return o; }", "vs_4_0");
	ID3DBlob *psc = compile("Texture2D x; SamplerState s; float4 main(float4 p : SV_Position, float2 t : TEXCOORD0) : SV_Target { return x.Sample(s, t); }", "ps_4_0");
	// the geometry shader doubles what the vertex shader halved: without it the picture is wrong
	ID3DBlob *gsc = compile("struct O { float4 p : SV_Position; float2 t : TEXCOORD0; }; [maxvertexcount(3)] void main(triangle O i[3], inout TriangleStream<O> s) { for (int k = 0; k < 3; k++) { O o = i[k]; o.p.xy *= 2; s.Append(o); } }", "gs_4_0");
	if (!vsc || !psc || !gsc) return 1;
	ID3D11GeometryShader *gs;
	TRY(ID3D11Device_CreateGeometryShader(d, ID3D10Blob_GetBufferPointer(gsc), ID3D10Blob_GetBufferSize(gsc), NULL, &gs));
	ID3D11DeviceContext_GSSetShader(c, gs, NULL, 0);
	ID3D11VertexShader *vs; ID3D11PixelShader *ps; ID3D11InputLayout *layout;
	TRY(ID3D11Device_CreateVertexShader(d, ID3D10Blob_GetBufferPointer(vsc), ID3D10Blob_GetBufferSize(vsc), NULL, &vs));
	TRY(ID3D11Device_CreatePixelShader(d, ID3D10Blob_GetBufferPointer(psc), ID3D10Blob_GetBufferSize(psc), NULL, &ps));
	D3D11_INPUT_ELEMENT_DESC el = { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
	TRY(ID3D11Device_CreateInputLayout(d, &el, 1, ID3D10Blob_GetBufferPointer(vsc), ID3D10Blob_GetBufferSize(vsc), &layout));

	const DWORD colour[4] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffffff };	// from the top: red, green; blue, white
	DWORD texels[4]; for (int i = 0; i < 4; i++) texels[i] = 0xff000000 | colour[i];
	D3D11_TEXTURE2D_DESC td = { .Width = 2, .Height = 2, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = { 1, 0 }, .BindFlags = D3D11_BIND_SHADER_RESOURCE };
	D3D11_SUBRESOURCE_DATA init = { texels, 8 };
	ID3D11Texture2D *tex; ID3D11ShaderResourceView *view; ID3D11SamplerState *sampler;
	TRY(ID3D11Device_CreateTexture2D(d, &td, &init, &tex));
	TRY(ID3D11Device_CreateShaderResourceView(d, (ID3D11Resource *)tex, NULL, &view));
	D3D11_SAMPLER_DESC smp = { .Filter = D3D11_FILTER_MIN_MAG_MIP_POINT, .AddressU = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressV = D3D11_TEXTURE_ADDRESS_CLAMP, .AddressW = D3D11_TEXTURE_ADDRESS_CLAMP, .MaxLOD = D3D11_FLOAT32_MAX };
	TRY(ID3D11Device_CreateSamplerState(d, &smp, &sampler));

	float *v = malloc(N * 6 * sizeof *v);	// N triangles; each pair is a strip of the window from top to bottom
	for (int i = 0; i < N; i++) {
		float x0 = -1 + 2.f * (i / 2) / ((N + 1) / 2), x1 = -1 + 2.f * (i / 2 + 1) / ((N + 1) / 2), *q = v + i * 6;
		if (i & 1) q[0] = x1, q[1] = -1, q[2] = x1, q[3] = 1, q[4] = x0, q[5] = 1; else q[0] = x0, q[1] = -1, q[2] = x1, q[3] = -1, q[4] = x0, q[5] = 1;
	}
	D3D11_BUFFER_DESC bd = { .ByteWidth = N * 6 * sizeof *v, .BindFlags = D3D11_BIND_VERTEX_BUFFER };
	D3D11_SUBRESOURCE_DATA vinit = { v };
	ID3D11Buffer *vb;
	TRY(ID3D11Device_CreateBuffer(d, &bd, &vinit, &vb));
	ID3D11Texture2D *back, *copy; ID3D11RenderTargetView *target;
	TRY(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back));
	TRY(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)back, NULL, &target));
	D3D11_TEXTURE2D_DESC cd; ID3D11Texture2D_GetDesc(back, &cd);
	cd.Usage = D3D11_USAGE_STAGING; cd.BindFlags = 0; cd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; cd.MiscFlags = 0;
	TRY(ID3D11Device_CreateTexture2D(d, &cd, NULL, &copy));

	UINT stride = 8, offset = 0; D3D11_VIEWPORT vp = { 0, 0, W, H, 0, 1 };
	D3D11_RASTERIZER_DESC rd = { .FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthClipEnable = TRUE };
	ID3D11RasterizerState *raster;
	TRY(ID3D11Device_CreateRasterizerState(d, &rd, &raster));
	ID3D11DeviceContext_IASetInputLayout(c, layout);
	ID3D11DeviceContext_IASetVertexBuffers(c, 0, 1, &vb, &stride, &offset);
	ID3D11DeviceContext_IASetPrimitiveTopology(c, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D11DeviceContext_VSSetShader(c, vs, NULL, 0); ID3D11DeviceContext_PSSetShader(c, ps, NULL, 0);
	ID3D11DeviceContext_PSSetShaderResources(c, 0, 1, &view); ID3D11DeviceContext_PSSetSamplers(c, 0, 1, &sampler);
	ID3D11DeviceContext_RSSetState(c, raster); ID3D11DeviceContext_RSSetViewports(c, 1, &vp);
	float black[4] = { 0, 0, 0, 1 };
#define DRAW() do { ID3D11DeviceContext_OMSetRenderTargets(c, 1, &target, NULL); ID3D11DeviceContext_ClearRenderTargetView(c, target, black); \
		ID3D11DeviceContext_RSSetState(c, raster); \
		ID3D11DeviceContext_Draw(c, N * 3, 0); } while (0)
	DRAW();
	ID3D11DeviceContext_CopyResource(c, (ID3D11Resource *)copy, (ID3D11Resource *)back);
	D3D11_MAPPED_SUBRESOURCE m;
	TRY(ID3D11DeviceContext_Map(c, (ID3D11Resource *)copy, 0, D3D11_MAP_READ, 0, &m));
	int wrong = 0, n = 0;
	for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
		if (abs(x - W / 2) > 1 && abs(y - H / 2) > 1) wrong += (((DWORD *)((char *)m.pData + y * m.RowPitch))[x] & 0xffffff) != colour[(y >= H / 2) * 2 + (x >= W / 2)];
	ID3D11DeviceContext_Unmap(c, (ID3D11Resource *)copy, 0);
	printf("%d of %d pixels wrong\n", wrong, W * H);

	// one large triangle, its edges only: its inside stays black. (The geometry shader makes it twice as large.)
	float tri[6] = { -0.8f, -0.8f, 0.8f, -0.8f, -0.8f, 0.8f };
	D3D11_BUFFER_DESC wd = { .ByteWidth = sizeof tri, .BindFlags = D3D11_BIND_VERTEX_BUFFER }; D3D11_SUBRESOURCE_DATA wi = { tri };
	ID3D11Buffer *wb; ID3D11RasterizerState *wire;
	TRY(ID3D11Device_CreateBuffer(d, &wd, &wi, &wb));
	rd.FillMode = D3D11_FILL_WIREFRAME;
	TRY(ID3D11Device_CreateRasterizerState(d, &rd, &wire));
	for (int lines = 1; lines >= 0; lines--) {	// then filled again: the state must not stay
		ID3D11DeviceContext_OMSetRenderTargets(c, 1, &target, NULL); ID3D11DeviceContext_ClearRenderTargetView(c, target, black);
		ID3D11DeviceContext_IASetVertexBuffers(c, 0, 1, &wb, &stride, &offset); ID3D11DeviceContext_RSSetState(c, lines ? wire : raster);
		ID3D11DeviceContext_Draw(c, 3, 0);
		ID3D11DeviceContext_CopyResource(c, (ID3D11Resource *)copy, (ID3D11Resource *)back);
		TRY(ID3D11DeviceContext_Map(c, (ID3D11Resource *)copy, 0, D3D11_MAP_READ, 0, &m));
		int lit = 0;
		for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) lit += (((DWORD *)((char *)m.pData + y * m.RowPitch))[x] & 0xffffff) != 0;
		ID3D11DeviceContext_Unmap(c, (ID3D11Resource *)copy, 0);
		int least = lines ? W + H : W * H * 3 / 10, most = lines ? 4 * (W + H) : W * H * 34 / 100;
		printf("%s: %d pixels%s\n", lines ? "wireframe" : "filled", lit, lit < least || lit > most ? ", WRONG" : "");
		wrong += lit < least || lit > most;
	}
	ID3D11DeviceContext_IASetVertexBuffers(c, 0, 1, &vb, &stride, &offset);

	// a compute shader: numbers into a buffer
	ID3DBlob *csc = compile("RWStructuredBuffer<uint> o; [numthreads(64, 1, 1)] void main(uint3 i : SV_DispatchThreadID) { o[i.x] = i.x * i.x + 7; }", "cs_5_0");
	if (!csc) return 1;
	ID3D11ComputeShader *cs; ID3D11Buffer *cb, *cr; ID3D11UnorderedAccessView *uav;
	TRY(ID3D11Device_CreateComputeShader(d, ID3D10Blob_GetBufferPointer(csc), ID3D10Blob_GetBufferSize(csc), NULL, &cs));
	D3D11_BUFFER_DESC ud = { .ByteWidth = 4096, .BindFlags = D3D11_BIND_UNORDERED_ACCESS, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = 4 };
	TRY(ID3D11Device_CreateBuffer(d, &ud, NULL, &cb));
	TRY(ID3D11Device_CreateUnorderedAccessView(d, (ID3D11Resource *)cb, NULL, &uav));
	ud = (D3D11_BUFFER_DESC){ .ByteWidth = 4096, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ };
	TRY(ID3D11Device_CreateBuffer(d, &ud, NULL, &cr));
	ID3D11DeviceContext_CSSetShader(c, cs, NULL, 0); ID3D11DeviceContext_CSSetUnorderedAccessViews(c, 0, 1, &uav, NULL);
	ID3D11DeviceContext_Dispatch(c, 16, 1, 1);
	ID3D11DeviceContext_CopyResource(c, (ID3D11Resource *)cr, (ID3D11Resource *)cb);
	TRY(ID3D11DeviceContext_Map(c, (ID3D11Resource *)cr, 0, D3D11_MAP_READ, 0, &m));
	int bad = 0; for (UINT i = 0; i < 1024; i++) bad += ((UINT *)m.pData)[i] != i * i + 7;
	ID3D11DeviceContext_Unmap(c, (ID3D11Resource *)cr, 0);
	printf("compute: %d of 1024 numbers wrong\n", bad); wrong += bad;
	double t0 = t = now(), worst = 0;
	while (now() - t0 < seconds) {
		MSG msg; while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg);
		DRAW();
		HRESULT h = IDXGISwapChain_Present(sc, 0, 0);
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
	// the window grows, as when a game goes full screen: the picture grows with it
	ID3D11RenderTargetView *none = NULL, *big; RECT now_;
	ID3D11DeviceContext_ClearState(c); ID3D11DeviceContext_OMSetRenderTargets(c, 1, &none, NULL);
	SetWindowPos(w, HWND_TOP, 0, 0, 900, 700, 0); GetClientRect(w, &now_);
	ID3D11RenderTargetView_Release(target); ID3D11Texture2D_Release(back);
	TRY(IDXGISwapChain_ResizeBuffers(sc, 0, now_.right, now_.bottom, DXGI_FORMAT_UNKNOWN, 0));
	TRY(IDXGISwapChain_GetBuffer(sc, 0, &IID_ID3D11Texture2D, (void **)&back));
	TRY(ID3D11Device_CreateRenderTargetView(d, (ID3D11Resource *)back, NULL, &big));
	for (int i = 0; i < 20; i++) { MSG msg; while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg); float y[4] = { 1, 1, 0, 1 }; ID3D11DeviceContext_ClearRenderTargetView(c, big, y); IDXGISwapChain_Present(sc, 1, 0); }
	Sleep(100);
	COLORREF far_ = GetPixel(dc, now_.right - 9, now_.bottom - 9);
	printf("grown to %ldx%ld: its far corner is %06lx\n", now_.right, now_.bottom, far_);
	if (far_ != CLR_INVALID && far_ != RGB(255, 255, 0)) { puts("the picture did not grow with the window"); wrong++; }
	// another program's window comes in front: the pictures go on behind it
	char self[MAX_PATH + 16] = "\""; GetModuleFileNameA(NULL, self + 1, MAX_PATH); strcat(self, "\" cover");
	STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
	if (CreateProcessA(NULL, self, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		HWND front = NULL; for (int i = 0; i < 100 && !front; i++) { Sleep(50); front = FindWindowA("lxcover", NULL); }
		Sleep(200);
		for (int i = 0; i < 20; i++) { MSG msg; while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&msg); float y[4] = { 0, 1, 0, 1 }; ID3D11DeviceContext_ClearRenderTargetView(c, big, y); IDXGISwapChain_Present(sc, 1, 0); }
		Sleep(100);
		HDC screen = GetDC(NULL); COLORREF over = GetPixel(screen, 300, 300), beside = GetPixel(screen, 500, 300);
		int bad_ = !front || (over != CLR_INVALID && over != RGB(255, 0, 0)) || (beside != CLR_INVALID && beside != RGB(0, 255, 0));
		printf("a window in front is %06lx, beside it %06lx%s\n", over, beside, bad_ ? ", WRONG" : ""); wrong += bad_;
		TerminateProcess(pi.hProcess, 0); WaitForSingleObject(pi.hProcess, 2000);
	}
	// a browser's clock: 30 pictures of the screen take half a second at 60 a second
	IDXGIOutput *out;
	if (SUCCEEDED(IDXGISwapChain_GetContainingOutput(sc, &out))) {
		t = now(); for (int i = 0; i < 30; i++) TRY(IDXGIOutput_WaitForVBlank(out));
		double took = now() - t; printf("30 waits for the screen: %.0f ms%s\n", took * 1e3, took > 1.5 ? ", TOO SLOW" : ""); wrong += took > 1.5;
	}
	int helper = opens(0), page = opens(1);
	printf("the GPU's device: a browser's helper process %s, a page's %s\n", helper < 0 ? "not tried" : helper ? "opens it" : "DOES NOT", page < 0 ? "not tried" : page ? "OPENS IT" : "does not");
	wrong += helper == 0 || page == 1;
	puts(wrong ? "WRONG" : "ok");
	return wrong ? 1 : 0;
}
