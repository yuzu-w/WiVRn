// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone Quest calibration. The color image NEVER contains a split pair.
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <algorithm>
#include <android/log.h>
#include <android_native_app_glue.h>
#include <vector>
#include <openxr/openxr_platform.h>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "SWProbe", __VA_ARGS__)
#define CHECK(call)                                          \
	do                                                   \
	{                                                    \
		auto result = (call);                        \
		if (XR_FAILED(result))                       \
		{                                            \
			LOG("%s failed: %d", #call, result); \
			throw 1;                             \
		}                                            \
	} while (0)

template <class F>
F function(XrInstance instance, const char * name)
{
	PFN_xrVoidFunction fn;
	CHECK(xrGetInstanceProcAddr(instance, name, &fn));
	return reinterpret_cast<F>(fn);
}

struct target
{
	XrSwapchain chain{};
	int w, h;
	std::vector<XrSwapchainImageOpenGLESKHR> images;

	target(XrSession session, int width, int height, GLenum format) : w(width), h(height)
	{
		XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
		info.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | (format == GL_DEPTH_COMPONENT24 ? XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT);
		info.format = format;
		info.width = w;
		info.height = h;
		info.sampleCount = info.faceCount = info.mipCount = 1;
		info.arraySize = 2;
		CHECK(xrCreateSwapchain(session, &info, &chain));
		uint32_t count;
		CHECK(xrEnumerateSwapchainImages(chain, 0, &count, nullptr));
		images.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
		CHECK(xrEnumerateSwapchainImages(chain, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data())));
	}

	XrSwapchainSubImage sub(uint32_t eye) const
	{
		return {chain, {{0, 0}, {w, h}}, eye};
	}

	template <class F>
	void draw(F paint)
	{
		uint32_t i;
		CHECK(xrAcquireSwapchainImage(chain, nullptr, &i));
		XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
		wait.timeout = XR_INFINITE_DURATION;
		CHECK(xrWaitSwapchainImage(chain, &wait));
		paint(images[i].image);
		glFlush();
		CHECK(xrReleaseSwapchainImage(chain, nullptr));
	}
};

static void run(android_app * app)
{
	auto activity = app->activity;
	XrLoaderInitInfoAndroidKHR loader{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR, nullptr, activity->vm, activity->clazz};
	function<PFN_xrInitializeLoaderKHR>(nullptr, "xrInitializeLoaderKHR")(reinterpret_cast<XrLoaderInitInfoBaseHeaderKHR *>(&loader));
	const char * extensions[] = {"XR_KHR_android_create_instance", "XR_KHR_opengl_es_enable", "XR_FB_space_warp", "XR_FB_display_refresh_rate"};
	XrInstanceCreateInfoAndroidKHR android{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR, nullptr, activity->vm, activity->clazz};
	XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO, &android};
	create.applicationInfo = {"SWProbe", 1, "WiVRn probe", 1, XR_MAKE_VERSION(1, 0, 0)};
	create.enabledExtensionCount = 4;
	create.enabledExtensionNames = extensions;
	XrInstance instance;
	CHECK(xrCreateInstance(&create, &instance));
	XrSystemGetInfo get{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
	XrSystemId system;
	CHECK(xrGetSystem(instance, &get, &system));
	XrSystemSpaceWarpPropertiesFB sw{XR_TYPE_SYSTEM_SPACE_WARP_PROPERTIES_FB};
	XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES, &sw};
	CHECK(xrGetSystemProperties(instance, system, &properties));
	XrGraphicsRequirementsOpenGLESKHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
	CHECK(function<PFN_xrGetOpenGLESGraphicsRequirementsKHR>(instance, "xrGetOpenGLESGraphicsRequirementsKHR")(instance, system, &req));

	auto display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	eglInitialize(display, nullptr, nullptr);
	const EGLint attrs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
	EGLConfig config;
	EGLint count;
	if (!eglChooseConfig(display, attrs, &config, 1, &count) || count < 1)
		throw 1;
	const EGLint contextAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	auto context = eglCreateContext(display, config, EGL_NO_CONTEXT, contextAttrs);
	const EGLint size[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
	auto surface = eglCreatePbufferSurface(display, config, size);
	if (!eglMakeCurrent(display, surface, surface, context))
		throw 1;
	XrGraphicsBindingOpenGLESAndroidKHR binding{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR, nullptr, display, config, context};
	XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO, &binding, 0, system};
	XrSession session;
	CHECK(xrCreateSession(instance, &sessionInfo, &session));
	constexpr XrPosef identity{{0, 0, 0, 1}, {}};
	XrReferenceSpaceCreateInfo ref{XR_TYPE_REFERENCE_SPACE_CREATE_INFO, nullptr, XR_REFERENCE_SPACE_TYPE_LOCAL, identity};
	XrSpace space;
	CHECK(xrCreateReferenceSpace(session, &ref, &space));
	const int w = sw.recommendedMotionVectorImageRectWidth, h = sw.recommendedMotionVectorImageRectHeight;
	LOG("MV size %dx%d", w, h);
	target color(session, 1536, 1536, GL_SRGB8_ALPHA8);
	target motion(session, w, h, GL_RGBA16F);
	target depth(session, w, h, GL_DEPTH_COMPONENT24);
	GLuint fbo;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	const auto stereo = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
	bool running = false;
	int frame = 0;
	while (!app->destroyRequested)
	{
		android_poll_source * src = nullptr;
		if (ALooper_pollOnce(running ? 0 : 20, nullptr, nullptr, reinterpret_cast<void **>(&src)) >= 0 && src)
			src->process(app, src);
		XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
		while (xrPollEvent(instance, &event) == XR_SUCCESS)
		{
			if (event.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
			{
				auto state = reinterpret_cast<XrEventDataSessionStateChanged *>(&event)->state;
				LOG("state=%d", state);
				if (state == XR_SESSION_STATE_READY)
				{
					XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO, nullptr, stereo};
					CHECK(xrBeginSession(session, &begin));
					running = true;
					function<PFN_xrRequestDisplayRefreshRateFB>(instance, "xrRequestDisplayRefreshRateFB")(session, 90);
				}
				if (state == XR_SESSION_STATE_STOPPING)
				{
					CHECK(xrEndSession(session));
					running = false;
				}
				if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING)
					goto finish;
			}
			event = {XR_TYPE_EVENT_DATA_BUFFER};
		}
		if (!running || app->destroyRequested)
			continue;
		XrFrameState fs{XR_TYPE_FRAME_STATE};
		CHECK(xrWaitFrame(session, nullptr, &fs));
		CHECK(xrBeginFrame(session, nullptr));
		XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO, nullptr, fs.predictedDisplayTime, XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
		if (!fs.shouldRender)
		{
			CHECK(xrEndFrame(session, &end));
			continue;
		}
		XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO, nullptr, stereo, fs.predictedDisplayTime, space};
		XrViewState state{XR_TYPE_VIEW_STATE};
		XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
		uint32_t n;
		CHECK(xrLocateViews(session, &locate, &state, 2, &n, views));
		if (n != 2)
			throw 1;
		// Same X and width in both rows. Green advances by 2% per real frame,
		// magenta is a zero-MV reference. Alternate direction every 16 frames.
		int phase = frame % 32;
		float x = .5f + (std::min(phase, 32 - phase) - 8) * .02f;
		float dx = (phase > 0 && phase <= 16) ? .04f : -.04f; // NDC, twice UV
		color.draw([&](GLuint image) {
			for (int eye = 0; eye < 2; ++eye)
			{
				glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, image, 0, eye);
				glClearColor(.02f, .02f, .02f, 1);
				glClear(GL_COLOR_BUFFER_BIT);
				glEnable(GL_SCISSOR_TEST);
				glScissor(int(color.w * x) - 10, 780, 20, 105);
				glClearColor(0, 1, 0, 1);
				glClear(GL_COLOR_BUFFER_BIT);
				glScissor(int(color.w * x) - 10, 651, 20, 105);
				glClearColor(1, 0, 1, 1);
				glClear(GL_COLOR_BUFFER_BIT);
				glDisable(GL_SCISSOR_TEST);
			}
		});
		depth.draw([&](GLuint z) {
			motion.draw([&](GLuint image) {
				for (int eye = 0; eye < 2; ++eye)
				{
					glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, image, 0, eye);
					glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, z, 0, eye);
					glClearDepthf(.96f);
					glClearColor(0, 0, 0, 0);
					glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
					glEnable(GL_SCISSOR_TEST);
					glScissor(0, h / 2, w, h / 2);
					glClearColor(dx, 0, 0, 0);
					glClear(GL_COLOR_BUFFER_BIT);
					glDisable(GL_SCISSOR_TEST);
					glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, 0, 0, 0);
				}
			});
		});
		if (auto err = glGetError())
		{
			LOG("GL error %x", err);
			throw 1;
		}
		XrCompositionLayerSpaceWarpInfoFB data[2];
		XrCompositionLayerProjectionView pv[2];
		for (unsigned i = 0; i < 2; ++i)
		{
			data[i] = {XR_TYPE_COMPOSITION_LAYER_SPACE_WARP_INFO_FB, nullptr, 0, motion.sub(i), identity, depth.sub(i), 0, 1, .1f, 100.f};
			pv[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW, &data[i], views[i].pose, views[i].fov, color.sub(i)};
		}
		XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION, nullptr, 0, space, 2, pv};
		auto layer = reinterpret_cast<XrCompositionLayerBaseHeader *>(&proj);
		end.layerCount = 1;
		end.layers = &layer;
		CHECK(xrEndFrame(session, &end));
		if (++frame % 45 == 0)
			LOG("frame=%d period=%.2f ms", frame, fs.predictedDisplayPeriod / 1e6);
	}
finish:
	xrDestroySession(session);
	xrDestroyInstance(instance);
	eglTerminate(display);
}

void android_main(android_app * app)
{
	JNIEnv * env;
	app->activity->vm->AttachCurrentThread(&env, nullptr);
	try
	{
		run(app);
	}
	catch (...)
	{
		LOG("Stopping probe");
	}
	app->activity->vm->DetachCurrentThread();
	ANativeActivity_finish(app->activity);
}
