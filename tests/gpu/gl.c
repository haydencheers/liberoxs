// SPDX-License-Identifier: GPL-3.0-or-later
// OpenGL 2 with a shader, a texture and a vertex buffer: gl.exe [SECONDS] [WIDTH HEIGHT] [TRIANGLES] [PAUSE ms]
// The picture is read back and compared; then frames a second, without waiting for the screen.
#include <windows.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include "crash.h"
#define GET(type, name) type name = (type)(void *)wglGetProcAddress(#name); if (!name) { puts("no " #name); return 1; }
static LRESULT CALLBACK proc(HWND w, UINT m, WPARAM a, LPARAM b) { return DefWindowProcA(w, m, a, b); }
static double now(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (double)c.QuadPart / f.QuadPart; }

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 3, W = argc > 3 ? atoi(argv[2]) : 640, H = argc > 3 ? atoi(argv[3]) : 480, N = argc > 4 ? atoi(argv[4]) : 300, pause = argc > 5 ? atoi(argv[5]) : 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	SAY_CRASHES(); WATCH();
	WNDCLASSA wc = { .lpfnWndProc = proc, .hInstance = GetModuleHandle(NULL), .lpszClassName = "lxgl", .style = CS_OWNDC };
	RegisterClassA(&wc);
	RECT r = { 0, 0, W, H }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	HWND w = CreateWindowA("lxgl", "OpenGL", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, r.right - r.left, r.bottom - r.top, 0, 0, wc.hInstance, 0);
	HDC d = GetDC(w);
	GetClientRect(w, &r); W = r.right; H = r.bottom;	// a window no larger than the screen allows
	PIXELFORMATDESCRIPTOR p = { sizeof p, 1, PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, PFD_TYPE_RGBA, 32 };
	p.cDepthBits = 24;
	double t = now();
	int f = ChoosePixelFormat(d, &p);
	SetPixelFormat(d, f, &p);
	HGLRC c = wglCreateContext(d);
	if (!c || !wglMakeCurrent(d, c)) { printf("no context: %lu\n", GetLastError()); return 1; }
	printf("OpenGL %s, %s, ready after %.0f ms\n", glGetString(GL_VERSION), glGetString(GL_RENDERER), (now() - t) * 1e3);
	GET(PFNGLCREATESHADERPROC, glCreateShader) GET(PFNGLSHADERSOURCEPROC, glShaderSource) GET(PFNGLCOMPILESHADERPROC, glCompileShader)
	GET(PFNGLCREATEPROGRAMPROC, glCreateProgram) GET(PFNGLATTACHSHADERPROC, glAttachShader) GET(PFNGLLINKPROGRAMPROC, glLinkProgram)
	GET(PFNGLUSEPROGRAMPROC, glUseProgram) GET(PFNGLGENBUFFERSPROC, glGenBuffers) GET(PFNGLBINDBUFFERPROC, glBindBuffer)
	GET(PFNGLBUFFERDATAPROC, glBufferData) GET(PFNGLGETPROGRAMIVPROC, glGetProgramiv)
	BOOL (WINAPI *interval)(int) = (void *)wglGetProcAddress("wglSwapIntervalEXT");
	if (interval) interval(0);
	const char *vs = "varying vec2 at; void main() { at = gl_Vertex.xy * 0.5 + 0.5; gl_Position = gl_Vertex; }";
	const char *fs = "uniform sampler2D tex; varying vec2 at; void main() { gl_FragColor = texture2D(tex, at); }";
	GLuint a = glCreateShader(GL_VERTEX_SHADER), b = glCreateShader(GL_FRAGMENT_SHADER), g = glCreateProgram(), vb, tx;
	glShaderSource(a, 1, &vs, NULL); glCompileShader(a); glShaderSource(b, 1, &fs, NULL); glCompileShader(b);
	glAttachShader(g, a); glAttachShader(g, b); glLinkProgram(g);
	GLint ok; glGetProgramiv(g, GL_LINK_STATUS, &ok); if (!ok) { puts("the shader did not link"); return 1; }
	glUseProgram(g);
	unsigned tex[4] = { 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff };	// red, green; blue, white
	glGenTextures(1, &tx); glBindTexture(GL_TEXTURE_2D, tx);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, tex);
	float *v = malloc(N * 6 * sizeof *v);	// N triangles; each pair is a strip of the window from top to bottom
	for (int i = 0; i < N; i++) {
		float x0 = -1 + 2.f * (i / 2) / ((N + 1) / 2), x1 = -1 + 2.f * (i / 2 + 1) / ((N + 1) / 2), *q = v + i * 6;
		if (i & 1) q[0] = x1, q[1] = -1, q[2] = x1, q[3] = 1, q[4] = x0, q[5] = 1; else q[0] = x0, q[1] = -1, q[2] = x1, q[3] = -1, q[4] = x0, q[5] = 1;
	}
	glGenBuffers(1, &vb); glBindBuffer(GL_ARRAY_BUFFER, vb); glBufferData(GL_ARRAY_BUFFER, N * 6 * sizeof *v, v, GL_STATIC_DRAW);
	glVertexPointer(2, GL_FLOAT, 0, 0); glEnableClientState(GL_VERTEX_ARRAY);
	glViewport(0, 0, W, H);
	unsigned *px = malloc(W * H * 4); int wrong = 0, n = 0;
	glClear(GL_COLOR_BUFFER_BIT); glDrawArrays(GL_TRIANGLES, 0, N * 3);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) wrong += px[y * W + x] != tex[(y >= H / 2) * 2 + (x >= W / 2)];
	printf("%d of %d pixels wrong%s\n", wrong, W * H, glGetError() ? ", and an error" : "");
	double t0 = t = now(), worst = 0;
	while (now() - t0 < seconds) {
		MSG m; while (PeekMessage(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessage(&m);
		glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT); glDrawArrays(GL_TRIANGLES, 0, N * 3); BOOL said = SwapBuffers(d);
		lively++;
		if (n == 0) printf("first frame shown: %d, error %lu\n", said, GetLastError());
		if (pause) Sleep(pause);
		double e = now(); if (n++ > 5 && e - t > worst) worst = e - t; t = e;
	}
	printf("%dx%d, %d triangles: %.0f frames a second, worst %.0f ms\n", W, H, N, n / (now() - t0), worst * 1e3);
	glFinish(); Sleep(50);
	COLORREF want[4] = { RGB(0, 0, 255), RGB(255, 255, 255), RGB(255, 0, 0), RGB(0, 255, 0) };	// from the top
	for (int i = 0; i < 4; i++) {
		COLORREF is = GetPixel(d, i & 1 ? W - 9 : 9, i & 2 ? H - 9 : 9);
		if (is != CLR_INVALID && is != want[i]) { printf("the window's corner %d is %06lx, not %06lx\n", i, is, want[i]); wrong++; }
	}
	wglMakeCurrent(NULL, NULL); puts("context let go"); wglDeleteContext(c); puts("ok");
	return wrong ? 1 : 0;
}
