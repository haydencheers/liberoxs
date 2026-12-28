// SPDX-License-Identifier: GPL-3.0-or-later
// A Direct3D 11 demo with what games use: demo11.exe [SECONDS [PICTURE.bmp]]; without SECONDS until its window closes.
// Shadow map, tessellated ground, instanced shapes, 4x multisampling in high range, particles moved by a compute shader and
// drawn by a geometry shader, glow by compute shaders, mipmaps. PICTURE is a frame at a fixed time, to compare drivers with.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include "crash.h"
#define TRY(x) do { HRESULT h_ = (x); if (FAILED(h_)) { printf("line %d: %08lx\n", __LINE__, h_); exit(1); } } while (0)

static const char *common = R"(
cbuffer Frame : register(b0) {
	row_major float4x4 view; row_major float4x4 light;
	float4 eye; float4 sun; float4 clock; float4 right; float4 up; float4 forward;
};
Texture2D tiles : register(t0); Texture2D shadows : register(t1);
SamplerState smooth : register(s0); SamplerComparisonState compare : register(s1);

float3 sky(float3 d)
{
	float3 c = lerp(float3(1.1, 0.5, 0.25), float3(0.06, 0.13, 0.38), pow(saturate(d.y), 0.45));
	float s = saturate(dot(d, sun.xyz));
	c += float3(1.0, 0.55, 0.25) * pow(s, 12) * 0.6 + float3(1.0, 0.8, 0.6) * pow(s, 900) * 25;
	return d.y < 0 ? c * lerp(1, 0.25, saturate(-d.y * 6)) : c;
}
float hills(float2 p)
{
	float r = saturate((length(p) - 10) / 16);
	return r * r * (3 + 2.2 * sin(p.x * 0.31) * cos(p.y * 0.27) + 1.1 * sin(p.x * 0.83 + p.y * 0.61));
}
float lit(float3 p)
{
	float4 l = mul(float4(p, 1), light);
	float2 uv = float2(l.x * 0.5 + 0.5, 0.5 - l.y * 0.5);
	float sum = 0;
	for (int y = -1; y <= 1; y++) for (int x = -1; x <= 1; x++)
		sum += shadows.SampleCmpLevelZero(compare, uv + float2(x, y) / 2048.0, l.z - 0.0015);
	return sum / 9;
}
float3 shade(float3 p, float3 n, float3 colour, float metal, float rough)
{
	float3 v = normalize(eye.xyz - p), h = normalize(v + sun.xyz);
	float nl = saturate(dot(n, sun.xyz)), nv = clamp(dot(n, v), 0.001, 1), nh = saturate(dot(n, h)), a = rough * rough;
	float3 f0 = lerp(float3(0.04, 0.04, 0.04), colour, metal);
	float3 f = f0 + (1 - f0) * pow(1 - saturate(dot(v, h)), 5);
	float q = nh * nh * (a * a - 1) + 1, k = (rough + 1) * (rough + 1) / 8;
	float g = 1 / ((nl * (1 - k) + k) * (nv * (1 - k) + k));
	float3 bright = float3(5.0, 3.4, 2.0) * nl * lit(p + n * 0.03);
	float3 light0 = bright * (colour * (1 - metal) / 3.14 + f * a * a / (3.14 * q * q) * g / 4);
	float3 mirror = lerp(sky(reflect(-v, n)), float3(0.38, 0.27, 0.27), rough);
	float3 fe = f0 + (1 - f0) * pow(1 - nv, 5) * (1 - rough);
	return light0 + mirror * fe + colour * (1 - metal) * lerp(float3(0.16, 0.11, 0.1), float3(0.2, 0.25, 0.42), n.y * 0.5 + 0.5);
}
)";

static const char *shapes = R"(
struct In { float3 p : POSITION; float3 n : NORMAL; float4 place : PLACE; float4 colour : COLOUR; float4 turn : TURN; };
struct V { float4 at : SV_Position; float3 p : WORLD; float3 n : NORMAL; float4 colour : COLOUR; float rough : ROUGH; };
float3 spin(float3 p, float a) { float s = sin(a), c = cos(a); return float3(p.x * c + p.z * s, p.y, p.z * c - p.x * s); }
V vs(In i)
{
	V o; float a = i.turn.y + clock.x * i.turn.z;
	o.p = spin(i.p * i.place.w, a) + i.place.xyz; o.n = spin(i.n, a);
	o.at = mul(float4(o.p, 1), view); o.colour = i.colour; o.rough = i.turn.x;
	return o;
}
float4 shadow_vs(In i) : SV_Position { return mul(float4(spin(i.p * i.place.w, i.turn.y + clock.x * i.turn.z) + i.place.xyz, 1), light); }
float4 ps(V i) : SV_Target { return float4(shade(i.p, normalize(i.n), i.colour.rgb, i.colour.a, i.rough), 1); }
)";

static const char *ground = R"(
struct P { float2 p : CORNER; };
struct Cuts { float edge[4] : SV_TessFactor; float inside[2] : SV_InsideTessFactor; };
struct V { float4 at : SV_Position; float3 p : WORLD; };
P vs(uint i : SV_VertexID)
{
	uint patch = i / 4, corner = i % 4; P o;
	o.p = float2(patch % 32 + (corner & 1), patch / 32 + (corner >> 1)) * 2.5 - 40;
	return o;
}
float cut(float2 a, float2 b) { return clamp(160 / (distance(eye.xz, (a + b) / 2) + 2), 1, 16); }
Cuts cuts(InputPatch<P, 4> i)
{
	Cuts o;
	o.edge[0] = cut(i[0].p, i[2].p); o.edge[1] = cut(i[0].p, i[1].p); o.edge[2] = cut(i[1].p, i[3].p); o.edge[3] = cut(i[2].p, i[3].p);
	o.inside[0] = (o.edge[1] + o.edge[3]) / 2; o.inside[1] = (o.edge[0] + o.edge[2]) / 2;
	return o;
}
[domain("quad")] [partitioning("fractional_even")] [outputtopology("triangle_cw")] [outputcontrolpoints(4)] [patchconstantfunc("cuts")]
P hs(InputPatch<P, 4> i, uint n : SV_OutputControlPointID) { return i[n]; }
[domain("quad")]
V ds(Cuts c, float2 uv : SV_DomainLocation, const OutputPatch<P, 4> i)
{
	V o; float2 p = lerp(lerp(i[0].p, i[1].p, uv.x), lerp(i[2].p, i[3].p, uv.x), uv.y);
	o.p = float3(p.x, hills(p), p.y); o.at = mul(float4(o.p, 1), view);
	return o;
}
float4 ps(V i) : SV_Target
{
	float2 p = i.p.xz; float e = 0.05;
	float3 n = normalize(float3(hills(p - float2(e, 0)) - hills(p + float2(e, 0)), 2 * e, hills(p - float2(0, e)) - hills(p + float2(0, e))));
	float4 t = tiles.Sample(smooth, p / 4);
	float far = saturate((length(p) - 10) / 6);
	float3 c = shade(i.p, n, lerp(t.rgb, float3(0.13, 0.17, 0.07) * (0.8 + 0.4 * sin(p.x * 2.1) * sin(p.y * 1.7)), far), 0, lerp(t.a, 0.95, far));
	float d = distance(eye.xyz, i.p), fog = 1 - exp(-d * d * 0.0004);
	return float4(lerp(c, sky(normalize(float3(i.p.x - eye.x, 0.5, i.p.z - eye.z))) * 0.8, fog), 1);
}
)";

static const char *screen = R"(
struct V { float4 at : SV_Position; float2 uv : UV; };
Texture2D scene : register(t2); Texture2D glow : register(t3);
V vs(uint i : SV_VertexID) { V o; o.uv = float2(i & 1, i >> 1) * 2; o.at = float4(o.uv.x * 2 - 1, 1 - o.uv.y * 2, 1, 1); return o; }
float4 sky_ps(V i) : SV_Target
{
	float2 p = float2(i.uv.x * 2 - 1, 1 - i.uv.y * 2);
	return float4(sky(normalize(forward.xyz + right.xyz * p.x + up.xyz * p.y)), 1);
}
float4 end_ps(V i) : SV_Target
{
	float3 c = scene.Load(int3(i.at.xy, 0)).rgb + glow.SampleLevel(smooth, i.uv, 0).rgb * 0.9;
	float2 q = i.uv - 0.5;
	c *= 1 - dot(q, q) * 0.7;
	c = c * (2.51 * c + 0.03) / (c * (2.43 * c + 0.59) + 0.14);
	return float4(pow(saturate(c), 1 / 2.2), 1);
}
)";

static const char *sparks = R"(
struct Spark { float4 p; float4 colour; };
struct V { float4 p : SPARK; float4 colour : COLOUR; };
struct G { float4 at : SV_Position; float2 uv : UV; float4 colour : COLOUR; };
StructuredBuffer<Spark> from : register(t4); RWStructuredBuffer<Spark> to : register(u0);
float rnd(uint n) { n = (n ^ 61) ^ (n >> 16); n *= 9; n ^= n >> 4; n *= 0x27d4eb2d; n ^= n >> 15; return (n & 0xffffff) / 16777216.0; }
[numthreads(256, 1, 1)]
void cs(uint3 id : SV_DispatchThreadID)
{
	uint i = id.x; float life = 2 + rnd(i * 4) * 2, age = frac(clock.x / life + rnd(i * 4 + 1)) * life;
	float a = rnd(i * 4 + 2) * 6.2832 + clock.x * 0.4, out_ = 0.6 + rnd(i * 4 + 3) * 1.6, s, c;
	sincos(a, s, c);
	float3 p = float3(c * out_ * age, 5.2 + (4.5 + rnd(i * 4 + 3) * 2) * age - 4.9 * age * age, s * out_ * age);
	if (p.y < 0.05) p.y = 0.05 + 0.4 * abs(sin(age * 7)) * saturate(life - age) * 0.3;
	Spark o; o.p = float4(p, 0.028 * saturate((life - age) * 2));
	o.colour = float4(lerp(float3(1.5, 0.7, 0.2), float3(0.5, 0.12, 0.7), age / life), 1);
	to[i] = o;
}
V vs(uint i : SV_VertexID) { V o; o.p = from[i].p; o.colour = from[i].colour; return o; }
[maxvertexcount(4)]
void gs(point V i[1], inout TriangleStream<G> s)
{
	for (int n = 0; n < 4; n++) {
		G o; o.uv = float2(n & 1, n >> 1) * 2 - 1; o.colour = i[0].colour;
		o.at = mul(float4(i[0].p.xyz + (normalize(right.xyz) * o.uv.x - normalize(up.xyz) * o.uv.y) * i[0].p.w, 1), view);
		s.Append(o);
	}
}
float4 ps(G i) : SV_Target { float d = saturate(1 - dot(i.uv, i.uv)); return float4(i.colour.rgb * d * d, 0); }
)";

static const char *glow = R"(
Texture2D scene : register(t2); Texture2D half_ : register(t3); RWTexture2D<float4> to : register(u0);
[numthreads(8, 8, 1)]
void bright(uint3 i : SV_DispatchThreadID)
{
	float3 sum = 0;
	for (uint y = 0; y < 4; y++) for (uint x = 0; x < 4; x++) sum += min(scene.Load(int3(i.xy * 4 + uint2(x, y), 0)).rgb, 20);
	sum /= 16;
	to[i.xy] = float4(sum * saturate((max(sum.r, max(sum.g, sum.b)) - 1.1) / 1.5), 1);
}
void blur(int2 at, int2 step)
{
	uint w, h; half_.GetDimensions(w, h);
	float3 sum = 0; float all = 0;
	for (int n = -12; n <= 12; n++) {
		float k = exp(-n * n / 50.0);
		sum += half_.Load(int3(clamp(at + step * n, int2(0, 0), int2(w - 1, h - 1)), 0)).rgb * k; all += k;
	}
	to[at] = float4(sum / all, 1);
}
[numthreads(8, 8, 1)] void across(uint3 i : SV_DispatchThreadID) { blur(int2(i.xy), int2(1, 0)); }
[numthreads(8, 8, 1)] void down(uint3 i : SV_DispatchThreadID) { blur(int2(i.xy), int2(0, 1)); }
)";

struct V3 { float x, y, z; };
static V3 operator+(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static V3 operator-(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static V3 operator*(V3 a, float s) { return { a.x * s, a.y * s, a.z * s }; }
static float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static V3 norm(V3 a) { return a * (1 / sqrtf(dot(a, a))); }
struct Vertex { V3 p, n; };
struct Instance { float place[4], colour[4], turn[4]; };	// where and size; colour and metal; roughness, angle, speed
struct Mesh { UINT first, count, from, instances; };
struct M4 { float m[4][4]; };
struct Frame { M4 view, light; float eye[4], sun[4], clock[4], right[4], up[4], forward[4]; };

static M4 looking(V3 eye, V3 r, V3 u, V3 f, const float scale[2], bool deep, float near_, float far_)
{
	M4 o = {}; V3 axes[3] = { r * scale[0], u * scale[1], f };
	float a = deep ? far_ / (far_ - near_) : 1 / (far_ - near_), b = deep ? -near_ * a : -near_ / (far_ - near_);
	for (int c = 0; c < 2; c++) { o.m[0][c] = axes[c].x; o.m[1][c] = axes[c].y; o.m[2][c] = axes[c].z; o.m[3][c] = -dot(axes[c], eye); }
	float z[4] = { f.x, f.y, f.z, -dot(f, eye) };
	for (int i = 0; i < 4; i++) { o.m[i][2] = z[i] * a + (i == 3 ? b : 0); o.m[i][3] = deep ? z[i] : i == 3; }
	return o;
}

static ID3D11Device *d; static ID3D11DeviceContext *c; static UINT W = 1280, H = 720;
static bool open_ = true;
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b)
{
	if (m == WM_DESTROY || (m == WM_KEYDOWN && a == VK_ESCAPE)) { open_ = false; return 0; }
	return DefWindowProcA(w, m, a, b);
}
static double now() { LARGE_INTEGER n, f; QueryPerformanceCounter(&n); QueryPerformanceFrequency(&f); return (double)n.QuadPart / f.QuadPart; }
static ID3DBlob *compile(const char *source, const char *entry, const char *profile)
{
	std::vector<char> text(strlen(common) + strlen(source) + 1); strcpy(text.data(), common); strcat(text.data(), source);
	ID3DBlob *code = NULL, *why = NULL;
	if (FAILED(D3DCompile(text.data(), text.size() - 1, NULL, NULL, NULL, entry, profile, 0, 0, &code, &why)) || !code) {
		printf("no %s %s: %s\n", profile, entry, why ? (char *)why->GetBufferPointer() : "?"); exit(1);
	}
	lively++;
	return code;
}
#define SHADER(Kind, var, source, entry, profile) ID3D11##Kind##Shader *var; { ID3DBlob *b = compile(source, entry, profile); \
	TRY(d->Create##Kind##Shader(b->GetBufferPointer(), b->GetBufferSize(), NULL, &var)); b->Release(); }

struct Target { ID3D11Texture2D *t; ID3D11RenderTargetView *rt; ID3D11ShaderResourceView *sr; ID3D11UnorderedAccessView *ua; };
static Target target(UINT w, UINT h, UINT samples, UINT bind)
{
	Target o = {}; D3D11_TEXTURE2D_DESC td = { w, h, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, { samples, 0 }, D3D11_USAGE_DEFAULT, bind, 0, 0 };
	TRY(d->CreateTexture2D(&td, NULL, &o.t));
	if (bind & D3D11_BIND_RENDER_TARGET) TRY(d->CreateRenderTargetView(o.t, NULL, &o.rt));
	if (bind & D3D11_BIND_SHADER_RESOURCE) TRY(d->CreateShaderResourceView(o.t, NULL, &o.sr));
	if (bind & D3D11_BIND_UNORDERED_ACCESS) TRY(d->CreateUnorderedAccessView(o.t, NULL, &o.ua));
	return o;
}
static ID3D11Buffer *buffer(const void *data, UINT size, UINT bind, UINT step = 0)
{
	D3D11_BUFFER_DESC bd = { size, D3D11_USAGE_DEFAULT, bind, 0, step ? (UINT)D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : 0, step };
	D3D11_SUBRESOURCE_DATA sd = { data, 0, 0 }; ID3D11Buffer *b;
	TRY(d->CreateBuffer(&bd, data ? &sd : NULL, &b));
	return b;
}

int main(int argc, char **argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 1e9; const char *picture = argc > 2 ? argv[2] : NULL;
	setvbuf(stdout, NULL, _IONBF, 0);
	SAY_CRASHES();
	if (argc > 1) WATCH();
	WNDCLASSA wc = {}; wc.lpfnWndProc = proc; wc.hInstance = GetModuleHandle(NULL); wc.lpszClassName = "lxdemo11"; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
	RegisterClassA(&wc);
	RECT r = { 0, 0, (LONG)W, (LONG)H }; AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE);
	HWND w = CreateWindowA("lxdemo11", "Direct3D 11 demo", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE, 10, 10, r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
	DXGI_SWAP_CHAIN_DESC sd = {}; sd.BufferDesc.Width = W; sd.BufferDesc.Height = H; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.SampleDesc.Count = 1;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2; sd.OutputWindow = w; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
	IDXGISwapChain *sc; D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
	TRY(D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &level, 1, D3D11_SDK_VERSION, &sd, &sc, &d, NULL, &c));
	IDXGIDevice *xd; IDXGIAdapter *ad; DXGI_ADAPTER_DESC desc;
	TRY(d->QueryInterface(__uuidof(IDXGIDevice), (void **)&xd)); TRY(xd->GetAdapter(&ad)); TRY(ad->GetDesc(&desc));
	char title[300]; snprintf(title, sizeof title, "Direct3D 11 demo: %ls", desc.Description); SetWindowTextA(w, title); puts(title);
	double begun = now();

	SHADER(Vertex, shape_vs, shapes, "vs", "vs_5_0"); SHADER(Vertex, shadow_vs, shapes, "shadow_vs", "vs_5_0"); SHADER(Pixel, shape_ps, shapes, "ps", "ps_5_0");
	SHADER(Vertex, ground_vs, ground, "vs", "vs_5_0"); SHADER(Hull, ground_hs, ground, "hs", "hs_5_0"); SHADER(Domain, ground_ds, ground, "ds", "ds_5_0");
	SHADER(Pixel, ground_ps, ground, "ps", "ps_5_0");
	SHADER(Vertex, screen_vs, screen, "vs", "vs_5_0"); SHADER(Pixel, sky_ps, screen, "sky_ps", "ps_5_0"); SHADER(Pixel, end_ps, screen, "end_ps", "ps_5_0");
	SHADER(Compute, spark_cs, sparks, "cs", "cs_5_0"); SHADER(Vertex, spark_vs, sparks, "vs", "vs_5_0"); SHADER(Geometry, spark_gs, sparks, "gs", "gs_5_0");
	SHADER(Pixel, spark_ps, sparks, "ps", "ps_5_0");
	SHADER(Compute, bright_cs, glow, "bright", "cs_5_0"); SHADER(Compute, across_cs, glow, "across", "cs_5_0"); SHADER(Compute, down_cs, glow, "down", "cs_5_0");
	D3D11_INPUT_ELEMENT_DESC el[] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
		{ "PLACE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 }, { "COLOUR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
		{ "TURN", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1 } };
	ID3D11InputLayout *layout; { ID3DBlob *b = compile(shapes, "vs", "vs_5_0"); TRY(d->CreateInputLayout(el, 5, b->GetBufferPointer(), b->GetBufferSize(), &layout)); }
	printf("shaders ready after %.0f ms\n", (now() - begun) * 1e3);

	// the shapes: a knot, a sphere, a column
	std::vector<Vertex> vs; std::vector<UINT> is; Mesh mesh[3];
	auto grid = [&](int m, UINT nu, UINT nv, auto at) {
		mesh[m].first = is.size(); UINT base = vs.size();
		for (UINT v = 0; v <= nv; v++) for (UINT u = 0; u <= nu; u++) vs.push_back(at((float)u / nu, (float)v / nv));
		for (UINT v = 0; v < nv; v++) for (UINT u = 0; u < nu; u++) { UINT a = base + v * (nu + 1) + u, b = a + nu + 1; for (UINT i : { a, b, a + 1, a + 1, b, b + 1 }) is.push_back(i); }
		mesh[m].count = is.size() - mesh[m].first;
	};
	const float pi = 3.14159265f;
	auto knot = [&](float t) { float a = t * 4 * pi, q = a * 1.5f, e = 1 + 0.45f * cosf(q); return V3{ e * cosf(a), 0.55f * sinf(q), e * sinf(a) }; };
	grid(0, 512, 32, [&](float u, float v) { V3 p = knot(u), f = norm(knot(u + 0.001f) - p), s = norm(cross(f, { 0, 1, 0 })), t = cross(s, f); V3 n = s * cosf(v * 2 * pi) + t * sinf(v * 2 * pi); return Vertex{ p + n * 0.2f, n }; });
	grid(1, 64, 32, [&](float u, float v) { V3 n = { sinf(v * pi) * cosf(u * 2 * pi), cosf(v * pi), sinf(v * pi) * sinf(u * 2 * pi) }; return Vertex{ n, n }; });
	grid(2, 48, 24, [&](float u, float v) { float a = u * 2 * pi, y = v < 0.04f ? 1 : 1 - (v - 0.04f) / 0.96f, wave = 1 + 0.06f * cosf(a * 12), rad = (0.42f - 0.08f * y + (y > 0.93f || y < 0.06f ? 0.12f : 0)) * wave * (v == 0 ? 0 : 1);
		return Vertex{ { rad * cosf(a), y * 5, rad * sinf(a) }, norm({ cosf(a) + 0.6f * sinf(a * 12) * sinf(a), 0, sinf(a) - 0.6f * sinf(a * 12) * cosf(a) }) }; });
	std::vector<Instance> all; auto put = [&](Instance i) { all.push_back(i); };
	mesh[0].from = 0; put({ { 0, 2.9f, 0, 1.6f }, { 1.0f, 0.72f, 0.3f, 1 }, { 0.22f, 0, 0.35f } }); mesh[0].instances = 1;
	mesh[1].from = all.size();
	for (int i = 0; i < 16; i++) { float a = i * pi / 8; bool m = i & 1; put({ { 5.4f * cosf(a), 0.62f, 5.4f * sinf(a), 0.62f }, { 0.5f + 0.45f * cosf(a), 0.5f + 0.45f * cosf(a + 2.1f), 0.5f + 0.45f * cosf(a + 4.2f), m ? 1.0f : 0.0f }, { 0.08f + 0.05f * i, 0, 0 } }); }
	for (int i = 0; i < 240; i++) { float a = i * 2.39996f, q = 11 + 24 * sqrtf(i / 240.0f), x = q * cosf(a), z = q * sinf(a), e = (q - 10) / 16; e = e > 1 ? 1 : e;
		float y = e * e * (3 + 2.2f * sinf(x * 0.31f) * cosf(z * 0.27f) + 1.1f * sinf(x * 0.83f + z * 0.61f)), s = 0.25f + 0.3f * ((i * 7) % 11) / 11; put({ { x, y + s * 0.05f, z, s * 1.6f }, { 0.35f, 0.32f, 0.3f, 0 }, { 0.8f, 0, 0 } }); }
	mesh[1].instances = all.size() - mesh[1].from; mesh[2].from = all.size();
	for (int i = 0; i < 12; i++) { float a = (i + 0.5f) * pi / 6; put({ { 8.2f * cosf(a), 0, 8.2f * sinf(a), 1 }, { 0.75f, 0.68f, 0.6f, 0 }, { 0.55f, 0, 0 } }); }
	mesh[2].instances = 12;
	ID3D11Buffer *vb[2] = { buffer(vs.data(), vs.size() * sizeof(Vertex), D3D11_BIND_VERTEX_BUFFER), buffer(all.data(), all.size() * sizeof(Instance), D3D11_BIND_VERTEX_BUFFER) };
	ID3D11Buffer *ib = buffer(is.data(), is.size() * 4, D3D11_BIND_INDEX_BUFFER), *cb = buffer(NULL, sizeof(Frame), D3D11_BIND_CONSTANT_BUFFER);
	const UINT SPARKS = 65536; ID3D11Buffer *sb = buffer(NULL, SPARKS * 32, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 32);
	ID3D11ShaderResourceView *spark_sr; ID3D11UnorderedAccessView *spark_ua; TRY(d->CreateShaderResourceView(sb, NULL, &spark_sr)); TRY(d->CreateUnorderedAccessView(sb, NULL, &spark_ua));

	// the floor's tiles, with mipmaps by the driver; its alpha is roughness
	std::vector<BYTE> px(512 * 512 * 4);
	for (int y = 0; y < 512; y++) for (int x = 0; x < 512; x++) { bool dark = (x / 128 + y / 128) & 1, seam = x % 128 < 3 || y % 128 < 3; int n = (x * 7919 ^ y * 6271) % 13; BYTE *q = &px[(y * 512 + x) * 4];
		q[0] = seam ? 25 : (dark ? 52 : 150) + n; q[1] = seam ? 22 : (dark ? 46 : 138) + n; q[2] = seam ? 20 : (dark ? 50 : 122) + n; q[3] = seam ? 230 : dark ? 50 : 90; }
	D3D11_TEXTURE2D_DESC td = { 512, 512, 0, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS };
	ID3D11Texture2D *tiles; ID3D11ShaderResourceView *tiles_sr; TRY(d->CreateTexture2D(&td, NULL, &tiles)); TRY(d->CreateShaderResourceView(tiles, NULL, &tiles_sr));
	c->UpdateSubresource(tiles, 0, NULL, px.data(), 2048, 0); c->GenerateMips(tiles_sr);

	ID3D11Texture2D *st, *zt, *back; ID3D11DepthStencilView *sz, *z; ID3D11ShaderResourceView *shadow_sr; ID3D11RenderTargetView *back_rt;
	td = { 2048, 2048, 1, 1, DXGI_FORMAT_R32_TYPELESS, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0 }; TRY(d->CreateTexture2D(&td, NULL, &st));
	D3D11_DEPTH_STENCIL_VIEW_DESC dd = {}; dd.Format = DXGI_FORMAT_D32_FLOAT; dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; TRY(d->CreateDepthStencilView(st, &dd, &sz));
	D3D11_SHADER_RESOURCE_VIEW_DESC vd = {}; vd.Format = DXGI_FORMAT_R32_FLOAT; vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; vd.Texture2D.MipLevels = 1; TRY(d->CreateShaderResourceView(st, &vd, &shadow_sr));
	td = { W, H, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, { 4, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0 }; TRY(d->CreateTexture2D(&td, NULL, &zt)); TRY(d->CreateDepthStencilView(zt, NULL, &z));
	Target many = target(W, H, 4, D3D11_BIND_RENDER_TARGET), one = target(W, H, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET), g[2];
	for (Target &t : g) t = target(W / 4, H / 4, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
	TRY(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back)); TRY(d->CreateRenderTargetView(back, NULL, &back_rt));
	D3D11_SAMPLER_DESC pd = {}; pd.Filter = D3D11_FILTER_ANISOTROPIC; pd.MaxAnisotropy = 8; pd.AddressU = pd.AddressV = pd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP; pd.MaxLOD = 100; pd.ComparisonFunc = D3D11_COMPARISON_NEVER;
	ID3D11SamplerState *samplers[2]; TRY(d->CreateSamplerState(&pd, &samplers[0]));
	pd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; pd.AddressU = pd.AddressV = pd.AddressW = D3D11_TEXTURE_ADDRESS_BORDER; pd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
	for (float &b : pd.BorderColor) b = 1; TRY(d->CreateSamplerState(&pd, &samplers[1]));
	D3D11_DEPTH_STENCIL_DESC zd = { TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_LESS_EQUAL }; ID3D11DepthStencilState *look; TRY(d->CreateDepthStencilState(&zd, &look));
	D3D11_BLEND_DESC bd = {}; bd.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, 15 }; ID3D11BlendState *add; TRY(d->CreateBlendState(&bd, &add));
	D3D11_RASTERIZER_DESC rd = {}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.MultisampleEnable = TRUE; ID3D11RasterizerState *both; TRY(d->CreateRasterizerState(&rd, &both));
	rd.DepthBias = 200; rd.SlopeScaledDepthBias = 1.5f; ID3D11RasterizerState *biased; TRY(d->CreateRasterizerState(&rd, &biased));

	auto shapes_ = [&](ID3D11VertexShader *v, ID3D11PixelShader *p) {
		UINT stride[2] = { sizeof(Vertex), sizeof(Instance) }, offset[2] = {};
		c->IASetInputLayout(layout); c->IASetVertexBuffers(0, 2, vb, stride, offset); c->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		c->VSSetShader(v, NULL, 0); c->PSSetShader(p, NULL, 0);
		for (Mesh &m : mesh) c->DrawIndexedInstanced(m.count, m.instances, m.first, 0, m.from);
	};
	ID3D11ShaderResourceView *none[5] = {}; ID3D11UnorderedAccessView *no_ua = NULL;
	auto draw = [&](float t) {
		float a = 0.75f + t * 0.12f, far_ = 14.5f; V3 eye = { far_ * cosf(a), 4.6f + 1.4f * sinf(t * 0.2f), far_ * sinf(a) }, f = norm(V3{ 0, 2.6f, 0 } - eye), rt = norm(cross({ 0, 1, 0 }, f)), up = cross(f, rt);
		V3 sun = norm({ -0.75f, 0.36f, -0.55f }), sf = sun * -1, sr = norm(cross({ 0, 1, 0 }, sf)), su = cross(sf, sr);
		float tall = 1.7f, scale[2] = { tall * H / W, tall }, ls[2] = { 1 / 15.0f, 1 / 15.0f };
		V3 wide = rt * (1 / scale[0]), high = up * (1 / scale[1]);
		Frame fr = { looking(eye, rt, up, f, scale, true, 0.1f, 200), looking(sun * 40, sr, su, sf, ls, false, 1, 90), { eye.x, eye.y, eye.z }, { sun.x, sun.y, sun.z }, { t }, { wide.x, wide.y, wide.z }, { high.x, high.y, high.z }, { f.x, f.y, f.z } };
		c->UpdateSubresource(cb, 0, NULL, &fr, 0, 0);
		c->VSSetConstantBuffers(0, 1, &cb); c->PSSetConstantBuffers(0, 1, &cb); c->GSSetConstantBuffers(0, 1, &cb); c->HSSetConstantBuffers(0, 1, &cb); c->DSSetConstantBuffers(0, 1, &cb); c->CSSetConstantBuffers(0, 1, &cb);
		c->PSSetSamplers(0, 2, samplers); c->PSSetShaderResources(0, 5, none);
		// particles move
		c->VSSetShaderResources(4, 1, none); c->CSSetShader(spark_cs, NULL, 0); c->CSSetUnorderedAccessViews(0, 1, &spark_ua, NULL); c->Dispatch(SPARKS / 256, 1, 1); c->CSSetUnorderedAccessViews(0, 1, &no_ua, NULL);
		// the shadow map
		D3D11_VIEWPORT sv = { 0, 0, 2048, 2048, 0, 1 }, vp = { 0, 0, (float)W, (float)H, 0, 1 };
		c->OMSetBlendState(NULL, NULL, ~0u); c->OMSetDepthStencilState(NULL, 0); c->RSSetState(biased); c->RSSetViewports(1, &sv);
		c->OMSetRenderTargets(0, NULL, sz); c->ClearDepthStencilView(sz, D3D11_CLEAR_DEPTH, 1, 0); shapes_(shadow_vs, NULL);
		// the scene
		float black[4] = {}; c->OMSetRenderTargets(1, &many.rt, z); c->ClearRenderTargetView(many.rt, black); c->ClearDepthStencilView(z, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
		ID3D11ShaderResourceView *in[2] = { tiles_sr, shadow_sr }; c->PSSetShaderResources(0, 2, in); c->RSSetState(both); c->RSSetViewports(1, &vp);
		shapes_(shape_vs, shape_ps);
		c->IASetInputLayout(NULL); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST);
		c->VSSetShader(ground_vs, NULL, 0); c->HSSetShader(ground_hs, NULL, 0); c->DSSetShader(ground_ds, NULL, 0); c->PSSetShader(ground_ps, NULL, 0); c->Draw(32 * 32 * 4, 0);
		c->HSSetShader(NULL, NULL, 0); c->DSSetShader(NULL, NULL, 0);
		c->OMSetDepthStencilState(look, 0); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(screen_vs, NULL, 0); c->PSSetShader(sky_ps, NULL, 0); c->Draw(3, 0);
		c->OMSetBlendState(add, NULL, ~0u); c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST); c->VSSetShaderResources(4, 1, &spark_sr);
		c->VSSetShader(spark_vs, NULL, 0); c->GSSetShader(spark_gs, NULL, 0); c->PSSetShader(spark_ps, NULL, 0); c->Draw(SPARKS, 0); c->GSSetShader(NULL, NULL, 0);
		c->OMSetBlendState(NULL, NULL, ~0u); c->OMSetRenderTargets(0, NULL, NULL);
		c->ResolveSubresource(one.t, 0, many.t, 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
		// the glow
		ID3D11ComputeShader *pass[3] = { bright_cs, across_cs, down_cs };
		for (int i = 0; i < 3; i++) {
			ID3D11ShaderResourceView *from[2] = { one.sr, i ? g[(i + 1) & 1].sr : NULL };
			c->CSSetShaderResources(2, 2, none); c->CSSetUnorderedAccessViews(0, 1, &g[i & 1].ua, NULL); c->CSSetShaderResources(2, 2, from);
			c->CSSetShader(pass[i], NULL, 0); c->Dispatch((W / 4 + 7) / 8, (H / 4 + 7) / 8, 1);
		}
		c->CSSetUnorderedAccessViews(0, 1, &no_ua, NULL); c->CSSetShaderResources(2, 2, none);
		// to the window's picture
		ID3D11ShaderResourceView *last[2] = { one.sr, g[0].sr }; c->OMSetRenderTargets(1, &back_rt, NULL); c->OMSetDepthStencilState(NULL, 0); c->PSSetShaderResources(2, 2, last);
		c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); c->VSSetShader(screen_vs, NULL, 0); c->PSSetShader(end_ps, NULL, 0); c->Draw(3, 0);
	};

	if (picture) {
		draw(6);
		D3D11_TEXTURE2D_DESC cd; back->GetDesc(&cd); cd.Usage = D3D11_USAGE_STAGING; cd.BindFlags = 0; cd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; cd.MiscFlags = 0;
		ID3D11Texture2D *copy; TRY(d->CreateTexture2D(&cd, NULL, &copy)); c->CopyResource(copy, back);
		D3D11_MAPPED_SUBRESOURCE m; TRY(c->Map(copy, 0, D3D11_MAP_READ, 0, &m)); lively++;
		std::vector<BYTE> out(W * H * 4);
		for (UINT y = 0; y < H; y++) for (UINT x = 0; x < W; x++) { BYTE *q = &out[((H - 1 - y) * W + x) * 4], *p = (BYTE *)m.pData + y * m.RowPitch + x * 4; q[0] = p[2]; q[1] = p[1]; q[2] = p[0]; q[3] = 255; }
		c->Unmap(copy, 0);
		BITMAPINFOHEADER ih = { sizeof ih, (LONG)W, (LONG)H, 1, 32, BI_RGB, W * H * 4 }; BITMAPFILEHEADER fh = { 0x4d42, (DWORD)(sizeof fh + sizeof ih + W * H * 4), 0, 0, sizeof fh + sizeof ih };
		FILE *o = fopen(picture, "wb"); if (o) { fwrite(&fh, sizeof fh, 1, o); fwrite(&ih, sizeof ih, 1, o); fwrite(out.data(), out.size(), 1, o); fclose(o); }
	}
	double t0 = now(), last = t0, worst = 0, shown = t0; int n = 0, since = 0;
	while (open_ && now() - t0 < seconds) {
		MSG msg; while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
		draw((float)(now() - t0));
		TRY(sc->Present(argc > 1 ? 0 : 1, 0)); lively++; since++;
		double e = now(); if (n++ > 20 && e - last > worst) worst = e - last; last = e;
		if (e - shown > 1) { char s[360]; snprintf(s, sizeof s, "%s, %.0f frames a second", title, since / (e - shown)); SetWindowTextA(w, s); shown = e; since = 0; }
	}
	printf("%ux%u: %.0f frames a second, worst %.0f ms\nok\n", W, H, n / (now() - t0), worst * 1e3);
	return 0;
}
