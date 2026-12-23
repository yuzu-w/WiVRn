/*
 * WiVRn SpaceWarp avatar motion pixel regression test. Run from the repo root:
 * g++ -std=c++20 tests/test_spacewarp_avatar_shader.cpp -lEGL -lGL -o /tmp/test_avatar_shader
 * LIBGL_ALWAYS_SOFTWARE=1 /tmp/test_avatar_shader
 *
 * Run the production fragment shader on surfaceless Mesa. Only adapt Vulkan
 * descriptor sets and the view index for single-eye desktop GL.
 */
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <string>

using namespace std;

int main()
{
	auto d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
	if (!eglInitialize(d, nullptr, nullptr))
		return 1;
	eglBindAPI(EGL_OPENGL_API);
	auto ctx = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, nullptr);
	if (!eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return 1;
	cout << glGetString(GL_RENDERER) << endl;
	ifstream file("client/shaders/spacewarp_depth.frag.glsl");
	string fs((istreambuf_iterator<char>(file)), {});
	size_t a;
	const string multiview = "#extension GL_EXT_multiview : require";
	fs.replace(fs.find(multiview), multiview.size(), "#define gl_ViewIndex 0");
	while ((a = fs.find("set = 0, ")) != string::npos)
		fs.erase(a, strlen("set = 0, "));
	GLuint prog = glCreateProgram();
	auto shader = [&](GLenum t, const char * s) {
		GLuint h = glCreateShader(t);
		glShaderSource(h, 1, &s, nullptr);
		glCompileShader(h);
		char log[4000] = {};
		glGetShaderInfoLog(h, sizeof(log), nullptr, log);
		if (*log)
			cerr << log;
		glAttachShader(prog, h);
	};
	shader(GL_VERTEX_SHADER, "#version 450\nlayout(location=0)out vec2 uv; void main(){uv=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(uv*2.-1.,0.,1.);}");
	shader(GL_FRAGMENT_SHADER, fs.c_str());
	glLinkProgram(prog);
	GLint linked;
	glGetProgramiv(prog, GL_LINK_STATUS, &linked);
	assert(linked);
	glUseProgram(prog);
	GLuint vao;
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);
	GLuint fbo, c, u;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glGenTextures(1, &c);
	glBindTexture(GL_TEXTURE_2D, c);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, 8, 8);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c, 0);
	assert(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
	glViewport(0, 0, 8, 8);
	glGenBuffers(1, &u);
	glBindBufferBase(GL_UNIFORM_BUFFER, 0, u);
	// std140 offsets in 32-bit words (944 B total). Eye 0 uses a constant previous
	// clip position so static motion at each pixel is known analytically.
	float data[236] = {};
	data[15] = 1;
	data[20] = .1;
	data[21] = 10;
	data[22] = .1;
	data[23] = 10;
	data[24] = log2(100) / 65535;
	data[25] = 10 / 9.9;
	data[26] = 1 / 9.9;
	data[27] = .1;
	int box[] = {2, 2, 5, 5};
	memcpy(data + 100, box, 16);
	data[208] = data[209] = data[210] = 1;
	data[212] = data[213] = 8;
	data[220] = data[221] = 8;
	data[222] = .001;
	data[223] = 1;
	unsigned ctl[] = {1, 0, 0, 2};
	// 20 cm plane with a far background texel to the left of (2,2).
	unsigned short depth[64];
	for (auto & x: depth)
		x = 9864;
	depth[2 * 8 + 1] = 55000;
	// Poison outside [2,5) x [2,5) to catch out-of-bbox fetches.
	short mv[128];
	for (auto & x: mv)
		x = 400;
	for (int y = 2; y < 5; y++)
		for (int x = 2; x < 5; x++)
			mv[(y * 8 + x) * 2] = mv[(y * 8 + x) * 2 + 1] = 0;
	// Valid zero at (2,2) and nonzero at (4,4).
	mv[36] = mv[37] = -32768;
	mv[72] = 150;
	mv[73] = -125;
	auto tex = [](int i, GLenum internal, GLenum fmt, GLenum type, void * ptr) {
		GLuint t;
		glGenTextures(1, &t);
		glActiveTexture(GL_TEXTURE0 + i);
		glBindTexture(GL_TEXTURE_2D_ARRAY, t);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, internal, 8, 8, 1, 0, fmt, type, ptr);
	};
	tex(1, GL_R16UI, GL_RED_INTEGER, GL_UNSIGNED_SHORT, depth);
	tex(2, GL_RG16I, GL_RG_INTEGER, GL_SHORT, mv);
	signed char flow[4 * 4 * 2] = {};
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	GLuint flow_tex = 0;
	auto upload_flow = [&]() {
		if (!flow_tex)
		{
			glGenTextures(1, &flow_tex);
			glActiveTexture(GL_TEXTURE3);
			glBindTexture(GL_TEXTURE_2D_ARRAY, flow_tex);
			glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
			glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		}
		else
		{
			glActiveTexture(GL_TEXTURE3);
			glBindTexture(GL_TEXTURE_2D_ARRAY, flow_tex);
		}
		glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RG8I, 4, 4, 1, 0, GL_RG_INTEGER, GL_BYTE, flow);
	};
	auto upload_depth = [&]() {
		glActiveTexture(GL_TEXTURE1);
		glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R16UI, 8, 8, 1, 0, GL_RED_INTEGER, GL_UNSIGNED_SHORT, depth);
	};
	upload_flow();
	float out[8][8][4];
	auto render = [&]() {
		memcpy(data + 224, ctl, sizeof(ctl));
		glBufferData(GL_UNIFORM_BUFFER, sizeof(data), data, GL_DYNAMIC_DRAW);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glReadPixels(0, 0, 8, 8, GL_RGBA, GL_FLOAT, out);
		assert(glGetError() == GL_NO_ERROR);
	};
	auto xyz = [&](int x, int y, float a, float b, float z) {
		auto p = out[y][x];
		if (!(fabs(p[0] - a) < .001 && fabs(p[1] - b) < .001 && fabs(p[2] - z) < .001))
		{
			cerr << x << "," << y << " actual " << p[0] << " " << p[1] << " " << p[2]
			     << " expected " << a << " " << b << " " << z << endl;
			exit(1);
		}
	};
	render();
	float z = out[0][0][2];
	assert(z > .45);

	// Absolute XY, valid zero, background rejection, one-ring extent and no diagonals.
	xyz(2, 2, 0, 0, 0);
	xyz(2, 1, 0, 0, 0);
	xyz(1, 2, -.625, -.375, .988924);
	xyz(4, 4, .15, -.125, 0);
	xyz(5, 4, .15, -.125, 0);
	xyz(6, 4, .625, .125, z);
	xyz(3, 3, -.125, -.125, z);
	xyz(3, 2, 0, 0, 0);
	// Disable fill, then check legacy residual semantics and invalid static projection.
	data[223] = 0;
	render();
	xyz(5, 4, .375, .125, z);
	xyz(2, 1, -.375, -.625, z);
	ctl[3] = 1;
	render();
	xyz(4, 4, .275, 0, z);
	xyz(2, 2, -.375, -.375, z);
	data[15] = -1;
	ctl[3] = 2;
	render();
	xyz(4, 4, .15, -.125, 0);
	xyz(1, 2, 0, 0, 0);
	ctl[3] = 0;
	render();
	xyz(4, 4, 0, 0, 0);

	// --- Stage 3 residual optical flow fusion tests (4x4 flow grid on 8x8 viewport) ---
	auto clear_flow = [&]() { memset(flow, 0, sizeof(flow)); };
	auto set_flow = [&](int fx, int fy, signed char dx, signed char dy) {
		flow[(fy * 4 + fx) * 2] = dx;
		flow[(fy * 4 + fx) * 2 + 1] = dy;
	};
	auto static_xy = [&](int x, int y) {
		return pair<float, float>{2.f * (x + 0.5f) / 8.f - 1.f, 2.f * (y + 0.5f) / 8.f - 1.f};
	};
	auto reset_eye_base = [&]() {
		memset(data, 0, sizeof(data));
		data[15] = 1;
		data[20] = .1f;
		data[21] = 10;
		data[22] = .1f;
		data[23] = 10;
		data[24] = log2(100.f) / 65535.f;
		data[25] = 10.f / 9.9f;
		data[26] = 1.f / 9.9f;
		data[27] = .1f;
		memcpy(data + 100, box, 16);
		data[208] = data[209] = data[210] = 1;
		data[212] = data[213] = 8;
		data[220] = data[221] = 8;
		data[222] = .001f;
		data[223] = 1;
		for (auto & x: depth)
			x = 9864;
		upload_depth();
	};

	// 1. Flow active on non-avatar pixel + 2. Avatar shielding (absolute, sentinel, legacy residual)
	reset_eye_base();
	clear_flow();
	set_flow(3, 0, 10, -5);
	set_flow(3, 1, 10, -5);
	set_flow(2, 0, 10, -5);
	set_flow(2, 1, 10, -5);
	// Strong flow behind avatar bbox [2,5)x[2,5)
	set_flow(1, 1, 50, 50);
	set_flow(2, 1, 50, 50);
	set_flow(1, 2, 50, 50);
	set_flow(2, 2, 50, 50);
	upload_flow();
	data[228] = 4;
	data[229] = 4;
	data[230] = 0.002f;
	data[231] = 0.002f;
	data[232] = 0.08f;
	data[233] = 0.35f;
	ctl[2] = 0;
	ctl[3] = 2;
	render();
	{
		auto [sx, sy] = static_xy(7, 0);
		xyz(7, 0, sx + 0.02f, sy - 0.01f, z);
		// Avatar absolute valid zero sentinel (2,2) and nonzero (4,4) shielded from flow
		xyz(2, 2, 0, 0, 0);
		xyz(4, 4, 0.15f, -0.125f, 0);
	}
	ctl[3] = 1;
	render();
	{
		auto [s2x, s2y] = static_xy(2, 2);
		auto [s4x, s4y] = static_xy(4, 4);
		xyz(2, 2, s2x, s2y, z);
		xyz(4, 4, s4x + 0.15f, s4y - 0.125f, z);
	}

	// 3. Depth-guided 2x2 upsampling: no bleed to foreground, thin static wire fallback, disabled gate blends
	reset_eye_base();
	for (int y = 4; y < 8; ++y)
		for (int x = 4; x < 8; ++x)
			depth[y * 8 + x] = 55000;
	depth[6 * 8 + 6] = 9864; // thin static foreground pixel surrounded by far moving flow cells
	upload_depth();
	clear_flow();
	set_flow(2, 2, 20, -10);
	set_flow(3, 2, 20, -10);
	set_flow(2, 3, 20, -10);
	set_flow(3, 3, 20, -10);
	upload_flow();
	data[228] = 4;
	data[229] = 4;
	data[230] = 0.002f;
	data[231] = 0.002f;
	data[232] = 0.08f;
	data[233] = 0.35f;
	ctl[2] = 0;
	ctl[3] = 0;
	render();
	const float z_far = out[5][5][2];
	{
		auto [s35x, s35y] = static_xy(3, 5);
		auto [s66x, s66y] = static_xy(6, 6);
		auto [s55x, s55y] = static_xy(5, 5);
		xyz(3, 5, s35x, s35y, z);                 // foreground edge: zero bleed from background
		xyz(6, 6, s66x, s66y, z);                 // thin static wire: w_sum == 0 -> static MV
		xyz(5, 5, s55x + 0.04f, s55y - 0.02f, z_far); // background interior: full flow
	}
	data[232] = 0.0f; // disable depth gate -> blends 0.25 of far moving cells into (3,5)
	render();
	{
		auto [s35x, s35y] = static_xy(3, 5);
		xyz(3, 5, s35x + 0.01f, s35y - 0.005f, z);
	}

	// 4. Hand ellipsoid non-double-counting (core hand_w=1, outside hand_w=0, rim 0<hand_w<1)
	reset_eye_base();
	clear_flow();
	for (int fy = 0; fy < 2; ++fy)
		for (int fx = 2; fx < 4; ++fx)
			set_flow(fx, fy, 20, -10);
	upload_flow();
	data[16] = -1.f;
	data[17] = 1.f;
	data[18] = -1.f;
	data[19] = 1.f;
	// hand_uv_aabb[0] covers full viewport
	data[28] = 0.f;
	data[29] = 0.f;
	data[30] = 1.f;
	data[31] = 1.f;
	// cur_hand_from_cur_view[0]: scale X by 7.0, Y/Z by 0.0
	data[36] = 7.f;
	data[51] = 1.f;
	// prev_clip_from_cur_view_hand[0]: constant (0.2, -0.1, 0.0, 1.0)
	data[80] = 0.2f;
	data[81] = -0.1f;
	data[83] = 1.f;
	// unit sphere at origin
	data[216] = data[217] = data[218] = 1.f;
	data[228] = 4;
	data[229] = 4;
	data[230] = 0.002f;
	data[231] = 0.002f;
	data[232] = 0.08f;
	data[233] = 0.35f;
	ctl[2] = 1;
	ctl[3] = 0;
	render();
	{
		// Row y=1, d=0.2000m (read exact ratio from (4,1)/(7,1) analytical tan_x)
		const float d0 = 0.1f * exp2(9864.f * log2(100.f) / 65535.f);
		auto [s4x, s4y] = static_xy(4, 1);
		auto [s6x, s6y] = static_xy(6, 1);
		auto [s7x, s7y] = static_xy(7, 1);
		// Core x=4: p_h.x = 7 * 0.125 * d0 ≈ 0.175 -> hand_w = 1 -> exact mv_hand (no flow!)
		xyz(4, 1, s4x - 0.2f, s4y + 0.1f, z);
		// Outside x=7: p_h.x = 7 * 0.875 * d0 ≈ 1.225 -> hand_w = 0 -> exact mv_static + flow
		xyz(7, 1, s7x + 0.04f, s7y - 0.02f, z);
		// Rim x=6: d2 in (0.5625, 1.0) -> exact convex mix(mv_static + flow, mv_hand, hand_w)
		const float px6 = 7.f * s6x * d0;
		const float d2 = px6 * px6;
		const float t = clamp((d2 - 1.f) / (0.5625f - 1.f), 0.f, 1.f);
		const float hw = t * t * (3.f - 2.f * t);
		assert(hw > 0.01f && hw < 0.99f);
		const float ex = (1.f - hw) * (s6x + 0.04f) + hw * (s6x - 0.2f);
		const float ey = (1.f - hw) * (s6y - 0.02f) + hw * (s6y + 0.1f);
		xyz(6, 1, ex, ey, z);
	}

	// 5. Radial max_ndc clamp: (30, 40) * 0.01 = (0.30, 0.40) len 0.50 -> (0.06, 0.08) len 0.10
	reset_eye_base();
	clear_flow();
	for (int i = 0; i < 16; ++i)
	{
		flow[i * 2] = 30;
		flow[i * 2 + 1] = 40;
	}
	upload_flow();
	data[228] = 4;
	data[229] = 4;
	data[230] = 0.01f;
	data[231] = 0.01f;
	data[232] = 0.08f;
	data[233] = 0.10f;
	ctl[2] = 0;
	ctl[3] = 0;
	render();
	{
		auto [sx, sy] = static_xy(7, 0);
		xyz(7, 0, sx + 0.06f, sy + 0.08f, z);
	}

	// 6. Negative scale and all-zero fast path
	clear_flow();
	set_flow(3, 0, 10, -5);
	set_flow(3, 1, 10, -5);
	upload_flow();
	data[230] = -0.002f;
	data[231] = -0.002f;
	data[233] = 0.35f;
	render();
	{
		auto [sx, sy] = static_xy(7, 0);
		xyz(7, 0, sx - 0.02f, sy + 0.01f, z);
	}
	clear_flow();
	upload_flow();
	render();
	{
		auto [sx, sy] = static_xy(7, 0);
		xyz(7, 0, sx, sy, z);
	}

	cout << "PASS absolute, sentinel, residual, bbox poison, single-ring fill, depth rejection, no-MV, invalid static projection, Stage 3 flow fusion, shielding, depth-guided upsampling, hand blend, clamp, negative scale and zero fast path" << endl;
}
