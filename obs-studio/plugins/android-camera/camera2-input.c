/* SPDX-License-Identifier: GPL-2.0-or-later */
// P-17 内置摄像头采集源（Camera2 NDK）。当前进度：a 权限总线、b 枚举相机、c 取帧进预览
// （AImageReader + capture session → obs_source_output_video）、d 分辨率/FPS 属性（照设备
// 自己那两张表挑档）、e 主界面一键前后置、f 生命周期与释放（退后台交还 + 失联重开，见
// camera2_video_tick）六条腿都在。欠的是真机那侧的判据：色彩对不对、NV12 半平面支、
// 会话参数支、以及"被别的应用抢走相机"这条真实路径（模拟器上撞不出来）。
//
// 五条从 NDK 30 的头注释里量出来的事实（不是推定，写下来免得下次再翻一遍头）：
//   1) 两个 tag 的类型不一样：ACAMERA_LENS_FACING 是 **byte**（头里那行原话
//      "byte (acamera_metadata_enum_android_lens_facing_t)"，NdkCameraMetadataTags.h:3244），
//      ACAMERA_SENSOR_ORIENTATION 是 **int32**（同文件 :5477）。所以读的时候要分两个口：
//      拿 u8 去读 int32 在小端下对"小于 256 的转角"碰巧数值相同 —— 那种能蒙对的代码不留。
//   2) ACameraManager_getCameraIdList 的头注释明说：返回的清单**可能是 Java 侧
//      CameraManager#getCameraIdList 的子集**，"as the NDK API does not support some legacy
//      camera hardware"。⇒ 这里数出来的台数比系统相机 App 能选的少是**设计如此**，
//      不是采集失败，报文案时别说成"没有相机"。
//   3) ACameraManager_openCamera 的 @return 文档里有 ACAMERA_ERROR_PERMISSION_DENIED 这一档
//      ⇒ 没授予 CAMERA 时 open 会明确报权限，不必靠猜。
//   4) 两个 close 的**同步性不一样**：ACameraDevice_close 原话 "Close the connection and free
//      this ACameraDevice synchronously … block until all capture requests … is complete"
//      （NdkCameraDevice.h:196-210），而 ACameraCaptureSession_close 是**异步**的 ——
//      "once all captures have completed and the session has been torn down, onClosed callback
//      will be called and the session will be removed from memory"（NdkCameraCaptureSession.h:440-443），
//      且 onClosed 之后"all access to this ACameraCaptureSession object will cause a crash"（:80）。
//      ⇒ 拆除顺序必须是 session.close() → device.close()（它把在途采集等干净）→ 再别碰 session；
//        并且 session 的回调**不能带 source 指针**（见下面 kSessionCallbacks 那段注释）。
//   5) d 腿量出来的一条：会话参数不是塞 ACameraMetadata，而是塞一个 ACaptureRequest ——
//      ACameraDevice_createCaptureSessionWithSessionParameters 的第 3 个实参原文是
//      `const ACaptureRequest* sessionParameters`（NdkCameraDevice.h:791-796）。所以那对帧率
//      只能走 ACameraDevice_createCaptureRequest + ACaptureRequest_setEntry_i32
//      （NdkCaptureRequest.h:218）；照记忆递一个 metadata 对象进去是编不过的。
//
// 为什么权限要绕一条 libobs 总线、而不是插件自己问：插件 .so 只链 libobs、没有 JavaVM，
// 而 checkSelfPermission 只长在 Java 的 Context 上。总线定义见 libobs/obs-android.h 的
// 相机权限段，由前端 OBSAndroidPermissions.cpp 注册。

#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCaptureRequest.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>

/* c 腿取帧用：AImageReader（自带一条专用回调线程）与 AImage（平面指针/行距/裁剪矩形）。
   NdkImageReader.h 会带进 ANativeWindow 的声明，不需要单独 include android/native_window.h。 */
#include <media/NdkImageReader.h>
#include <media/NdkImage.h>
#include <media/NdkMediaError.h>
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <unistd.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

/* 用 pthread_mutex_t 就要自己 include：util/threading.h 只在 _WIN32 分支里拉 pthread.h
 * （移植层包在 threading-windows.h 内），POSIX 那一支不拉。 */
#include <pthread.h>

/* 回调上下文与 AImageReader 生命周期封装（与屏幕源共用）。 */
#include <android-locale.h>
#include <aimage-source.h>

#include <obs-module.h>
#include <graphics/graphics.h>
#include <graphics/math-defs.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h> /* os_atomic_*（拆除协议那两个计数靠它）+ pthread_mutex_init_value */

#include <obs-android.h>

#define CAMERA_ID_LEN 64
#define MAX_CAMERAS 16

/* AImageReader 的缓冲数。头里两处把这变成一个硬前提：maxImages 至少 2，
 * acquireLatestImage 才谈得上"丢掉旧的只留最新"（NdkImageReader.h:264-268），
 * 而 acquire 数一旦等于 maxImages 又不 AImage_delete，之后一律 AMEDIA_IMGREADER_MAX_IMAGES_ACQUIRED。
 * 4 = 2（latest 的余量）+ 2（在途），不是猜的魔法数，d 腿要加第二路输出时再评估。 */
#define MAX_IMAGES 4

/* “自动”那一档向设备要的尺寸上限。超过它的尺寸多数机型也出得来，但那是要在 CPU 侧整帧拷贝
 * + 着色器转换的像素量，4K 一路预览在手机上会把视频线程拖住。d 腿之后这只是**自动档**的边界：
 * 属性里显式挑了一档（那一档必然是设备自己表里的）就照挑的走，不再拿它夹。 */
#define CAP_MAX_WIDTH  1920
#define CAP_MAX_HEIGHT 1080

/* f 腿那两个时间。
 * FRAME_STALL：一次会话连续这么久没吐出新帧就认定"这条路已经死了"。正常出帧是 33 ms 一帧，
 *   2 秒 = 60 帧的余量，误判不了。而它不是"多加的一道保险"，是**唯一的恢复出口**：
 *   onDisconnected/onError 那两条回调跑在相机框架的线程上、不许碰源（见回调上面那段注释），
 *   所以"设备被收走了"这件事只能由视频线程从这个计数上量出来 —— 失联后的恢复延迟就等于这一个数。
 * RETRY_BACKOFF：重开失败（最常见是别的应用正占着 = ACAMERA_ERROR_CAMERA_IN_USE）之后下一次
 *   尝试的间隔，1 s 起翻倍、封顶 5 s。不给退避的话 tick 会以帧率反复 openCamera：相机是独占设备，
 *   反复请求无法抢占其他应用，还会频繁记录失败。 */
#define FRAME_STALL_NS (2000ULL * 1000000ULL)
#define GPU_HIDDEN_DRAIN_NS (500ULL * 1000000ULL)
#define RETRY_BACKOFF_MIN_MS 1000ULL
#define RETRY_BACKOFF_MAX_MS 5000ULL

/* 一张表能记多少条。真机量到的量级：YUV_420_888 的输出尺寸十档上下、AE 帧率区间三五条，
 * 所以这两个数是宽裕的。超出的条目**丢掉并 WARNING**，不越界写 —— 设备给一张 200 档的表
 * 也只会让属性页变长，不值得为它动态分配。 */
#define MAX_SIZES 32
#define MAX_FPS_RANGES 16
#define MAX_HS_CONFIGS 32

struct camera2_hs_cfg {
	int32_t w, h;
	int32_t fps_lo, fps_hi;
};

/* 一台相机的能力快照：一次 ACameraManager_getCameraCharacteristics 读全，读完就 free 掉
 * 那份 metadata。建源/开采集/刷属性页三条路都要读，所以只读一次、别一个 tag 一次 get。 */
struct camera2_caps {
	int32_t w[MAX_SIZES];  // 受支持的 YUV_420_888 **输出**尺寸，按面积从大到小
	int32_t h[MAX_SIZES];
	int num_sizes;

	int32_t fps_lo[MAX_FPS_RANGES];  // ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES 拆成的对
	int32_t fps_hi[MAX_FPS_RANGES];
	int num_fps;

	struct camera2_hs_cfg hs[MAX_HS_CONFIGS]; // 高速录像配置（60/120/240 fps，走 Java 高速会话桥接）
	int num_hs;

	bool fps_is_session_key;  // AE_TARGET_FPS_RANGE 在不在 REQUEST_AVAILABLE_SESSION_KEYS 里
};

struct camera2_info {
	char id[CAMERA_ID_LEN];   // 洗过的：进日志、进属性文本、进 settings，见 scrub_id()
	char raw[CAMERA_ID_LEN];  // 原样：只拿去 ACameraManager_openCamera / getCameraCharacteristics
	int facing;               // ACAMERA_LENS_FACING_*，取不到 -1
	int orientation;          // ACAMERA_SENSOR_ORIENTATION，取不到 -1
	int focal_35mm;           // 35mm 等效焦距（mm），0 = 未知
	bool logical_multi;       // 是否具备 LOGICAL_MULTI_CAMERA 能力
	float zoom_min;           // CONTROL_ZOOM_RATIO_RANGE[0]，未知时 1.0f
	float zoom_max;           // CONTROL_ZOOM_RATIO_RANGE[1]，未知时 1.0f
};

/* 采集链：全部成员只在 activate 到 deactivate 之间存活（open_capture 建、close_capture 拆）。
 * 谁 owns 谁按头注释写死在下面，别"顺手"多释放一次：
 *   window 归 reader 所有（AImageReader_getWindow 的注释明令不许 ANativeWindow_release）
 *   output/container/target/request 各归本结构，逐个用自己的 free 函数收
 *   device 由 ACameraDevice_close 释放；session 由 ACameraCaptureSession_close 释放（异步）*/
struct camera2_stream {
	struct android_image_source img;
	/* GPU 零拷贝直通路径的 AImageReader（无回调线程，由渲染线程按需 acquireLatestImageAsync）。
	 * 生命周期由 c->mtx 串行创建/销毁，并由 c->gpu_mx 与 video_render / video_tick 同步。 */
	AImageReader *gpu_reader;
	ANativeWindow *gpu_window;
	bool gpu_mode;
	int64_t high_speed_id;
	int32_t gpu_format;

	ACameraDevice *device;
	ACameraCaptureSession *session;
	ACaptureSessionOutput *output;
	ACaptureSessionOutputContainer *container;
	ACameraOutputTarget *target;
	ACaptureRequest *request;
	/* 只给 createCaptureSessionWithSessionParameters 用的那个请求（帧率对当会话参数传进去）。
	 * 头里没写这个 const ACaptureRequest* 的所有权、也没说会话建好后还读不读它，所以按最坏情形
	 * 处理：建会话期间一直留着，等 session/device 都拆干净了再 free（见 close_capture_locked 尾部）。
	 * 没配帧率偏好时它是 NULL。 */
	ACaptureRequest *session_params;

	int32_t width, height; // 问设备要的尺寸（设备可能圆整，实际以每帧 AImage 为准）
	int32_t fps_lo, fps_hi; // 这次实际下发给 AE 的帧率对，0/0 = 没下发（用设备默认）
	int32_t auto_canvas_fps;
	char camera_id[CAMERA_ID_LEN];
	float zoom_min, zoom_max;
	float zoom_applied;
};

struct camera2_source {
	obs_source_t *source;
	ACameraManager *manager;

	char camera_id[CAMERA_ID_LEN];  // "" = 交给 facing_pref 挑第一台
	int facing_pref;                // -1 不挑 / 0 前 / 1 后
	volatile long color_space_pref; // enum video_colorspace
	volatile long color_range_pref; // enum video_range_type
	volatile long gpu_passthrough_pref;
	volatile long high_speed_disabled;
	float zoom_ratio_pref;
	int32_t last_canvas_fps;
	uint8_t *chroma;
	size_t chroma_capacity;

	/* d 腿的四件偏好（0 = 自动）。它们只是**意图**：真正下发前一定拿设备自己那张表验一遍，
	 * 表外的一律退回自动档并 WARNING —— 从别的机型拷过来的场景 JSON、或者换了一台相机，
	 * 都会让这里存着一个本机没有的档位，而那不该是"开不起来"。 */
	int32_t cap_w_pref, cap_h_pref;
	int32_t fps_lo_pref, fps_hi_pref;

	/* 画面旋转（度，0/90/180/270，默认 0）。设备侧只报 ACAMERA_SENSOR_ORIENTATION
	 * （"传感器装歪了多少度"），真正该转多少还要叠加**当前显示旋转**与**前置镜像**，
	 * 而这个插件至今没有一条腿去读 Display.getRotation —— 所以自动算出来的角度在本机
	 * 未必对，瞎猜会把本来正的画面转歪。这里给用户一个显式旋钮：默认 0 = 与本插件
	 * 历史行为完全一致（不转），要转的人在属性页里对着预览调到正为止。 */
	int rotation;
	volatile long rotation_atomic;

	pthread_mutex_t mtx;

	/* GPU 零拷贝状态：锁序始终为 c->mtx -> c->gpu_mx；video_render / get_width / get_height
	 * 仅获取 gpu_mx，永不获取 c->mtx；obs_enter_graphics() 永不在持有 c->mtx 或 gpu_mx 时调用。 */
	pthread_mutex_t gpu_mx;
	gs_android_external_texture_t *gpu_external;
	gs_texture_t *gpu_image;
	uint32_t gpu_width;
	uint32_t gpu_height;
	uint32_t gpu_tex_width;
	uint32_t gpu_tex_height;
	uint64_t gpu_last_render_ns;
	bool gpu_external_stale;
	volatile long gpu_active;
	volatile long gpu_received_frame;
	volatile long gpu_disabled;
	volatile long gpu_fallback_pending;
	volatile long cpu_width;
	volatile long cpu_height;

	struct camera2_stream s;

	uint64_t frames_out;
	uint64_t frames_dropped;

	/* f 腿的失联看门狗。除 frame_seq 外**只有视频线程读写**（tick / activate / deactivate /
	 * update 全在 obs-video.c:82 那根线程上，与 struct 顶上 mtx 那段注释量出来的是同一根），
	 * 所以那几个数既不原子也不上锁。
	 *   frame_seq     —— 唯一跨线程的那个：相机回调线程在 push_frame 里 +1，视频线程在 tick 里读，
	 *                    所以走 os_atomic_*。不复用 frames_out 是因为它是普通 uint64_t、
	 *                    只够写属性页那句文案（读到旧值无妨），而这个数要拿来做"拆了重开"的决定。
	 *   last_seq / last_alive_ns —— 上一次看到 seq 变化（或刚开好一次会话）的时间，看门狗的基准。
	 *   next_retry_ns / retry_ms —— 开不起来时的退避到期时间与当前间隔；都为 0 = 没背着。
	 *   stall_count           —— 连着判了几次失联，只用来给日志限量。 */
	volatile long frame_seq;
	long last_seq;
	uint64_t last_alive_ns;
	uint64_t next_retry_ns;
	uint64_t retry_ms;
	uint32_t stall_count;

	/* 属性页要把"为什么没画面"讲成人话。只写一次一条：多个失败点串起来反而看不出主因。 */
	char last_error[512];
};

static void format_locale_args(char *out, size_t out_sz, const char *key, const char *const *args, size_t nargs)
{
	if (!out || out_sz == 0)
		return;
	struct dstr msg;
	obs_android_format_locale(&msg, obs_module_text(key), args, nargs);
	obs_android_copy_utf8(out, out_sz, msg.array ? msg.array : "");
	dstr_free(&msg);
}

static const char *facing_name(int facing)
{
	switch (facing) {
	case ACAMERA_LENS_FACING_FRONT:
		return obs_module_text("Facing.Front");
	case ACAMERA_LENS_FACING_BACK:
		return obs_module_text("Facing.Back");
	case ACAMERA_LENS_FACING_EXTERNAL:
		return obs_module_text("Facing.External");
	default:
		return obs_module_text("Facing.Unknown");
	}
}

/* 取不到就返回 -1，不猜默认值 —— 属性页里"朝向未知"是有效信息，猜成"后置"会把一台读不到
 * 特性的相机伪装成正常相机。两个口按头注释的类型分开，理由见文件头第 1 条。 */
static int get_byte_tag(const ACameraMetadata *md, uint32_t tag)
{
	ACameraMetadata_const_entry entry;
	if (ACameraMetadata_getConstEntry(md, tag, &entry) != ACAMERA_OK)
		return -1;
	if (entry.count < 1 || !entry.data.u8)
		return -1;
	return (int) entry.data.u8[0];
}

static int get_int32_tag(const ACameraMetadata *md, uint32_t tag)
{
	ACameraMetadata_const_entry entry;
	if (ACameraMetadata_getConstEntry(md, tag, &entry) != ACAMERA_OK)
		return -1;
	if (entry.count < 1 || !entry.data.i32)
		return -1;
	return (int) entry.data.i32[0];
}

/* 相机 id 来自 Framework，是不受控输入：进日志/属性文本前先挡掉控制字符，
 * 否则一条日志能伪造出另一条（本项目对设备侧字符串的统一做法）。 */
static void scrub_id(char *dst, size_t dst_len, const char *src)
{
	size_t i = 0;
	for (; src && src[i] && i + 1 < dst_len; i++)
		dst[i] = (unsigned char) src[i] < 0x20 ? '?' : src[i];
	dst[i] = 0;
}

static const char *lens_kind_name(int focal_35mm)
{
	if (focal_35mm <= 18)
		return obs_module_text("Lens.UltraWide");
	if (focal_35mm <= 35)
		return obs_module_text("Lens.Wide");
	if (focal_35mm <= 65)
		return obs_module_text("Lens.Standard");
	return obs_module_text("Lens.Telephoto");
}

static float clamp_zoom_ratio(float zoom, float zmin, float zmax)
{
	if (zmin <= 0.0f || zmax <= 0.0f || zmax < zmin)
		return 1.0f;
	if (zoom < zmin)
		return zmin;
	if (zoom > zmax)
		return zmax;
	return zoom;
}

static void read_camera_optical_info(ACameraMetadata *md, struct camera2_info *c)
{
	c->focal_35mm = 0;
	c->logical_multi = false;
	c->zoom_min = 1.0f;
	c->zoom_max = 1.0f;
	if (!md)
		return;

	ACameraMetadata_const_entry ef, es;
	if (ACameraMetadata_getConstEntry(md, ACAMERA_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, &ef) == ACAMERA_OK &&
	    ef.type == ACAMERA_TYPE_FLOAT && ef.data.f && ef.count >= 1 && ef.data.f[0] > 0.0f &&
	    ACameraMetadata_getConstEntry(md, ACAMERA_SENSOR_INFO_PHYSICAL_SIZE, &es) == ACAMERA_OK &&
	    es.type == ACAMERA_TYPE_FLOAT && es.data.f && es.count >= 2 && es.data.f[0] > 0.0f && es.data.f[1] > 0.0f) {
		const double diag = hypot((double)es.data.f[0], (double)es.data.f[1]);
		if (diag > 0.1)
			c->focal_35mm = (int)lround((double)ef.data.f[0] * 43.2666 / diag);
	}

	ACameraMetadata_const_entry ec;
	if (ACameraMetadata_getConstEntry(md, ACAMERA_REQUEST_AVAILABLE_CAPABILITIES, &ec) == ACAMERA_OK &&
	    ec.type == ACAMERA_TYPE_BYTE && ec.data.u8) {
		for (uint32_t i = 0; i < ec.count; i++) {
			if (ec.data.u8[i] == ACAMERA_REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA) {
				c->logical_multi = true;
				break;
			}
		}
	}

	ACameraMetadata_const_entry ez;
	if (ACameraMetadata_getConstEntry(md, ACAMERA_CONTROL_ZOOM_RATIO_RANGE, &ez) == ACAMERA_OK &&
	    ez.type == ACAMERA_TYPE_FLOAT && ez.data.f && ez.count >= 2 && ez.data.f[0] > 0.0f &&
	    ez.data.f[1] >= ez.data.f[0]) {
		c->zoom_min = ez.data.f[0];
		c->zoom_max = ez.data.f[1];
	}
}

/* 枚举 + 逐台读静态特性。返回台数，<0 = 清单都没拿到。 */
static int enum_cameras(ACameraManager *manager, struct camera2_info *out, int max)
{
	if (!manager || !out || max <= 0)
		return -1;

	ACameraIdList *ids = NULL;
	const camera_status_t st = ACameraManager_getCameraIdList(manager, &ids);
	if (st != ACAMERA_OK || !ids) {
		blog(LOG_WARNING, "android-camera: 获取相机列表失败（camera_status=%d）", (int) st);
		return -1;
	}

	int n = 0;
	for (int i = 0; i < ids->numCameras && n < max; i++) {
		const char *raw_id = ids->cameraIds[i];
		char safe_id[CAMERA_ID_LEN];
		scrub_id(safe_id, sizeof(safe_id), raw_id ? raw_id : "");

		ACameraMetadata *md = NULL;
		if (ACameraManager_getCameraCharacteristics(manager, raw_id, &md) != ACAMERA_OK || !md) {
			blog(LOG_WARNING, "android-camera: 无法读取相机 '%s' 的静态特性，仍保留在列表中（朝向=未知）",
			     safe_id);
		}

		struct camera2_info *c = &out[n];
		memcpy(c->id, safe_id, sizeof(c->id));
		if (raw_id) {
			memcpy(c->raw, raw_id, sizeof(c->raw));
			c->raw[sizeof(c->raw) - 1] = 0;
			if (strlen(raw_id) >= sizeof(c->raw))
				blog(LOG_WARNING,
				     "android-camera: 相机 ID 长度超过上限 %d，已被截断，无法打开该设备",
				     CAMERA_ID_LEN);
		} else {
			c->raw[0] = 0;
		}
		c->facing = md ? get_byte_tag(md, ACAMERA_LENS_FACING) : -1;
		c->orientation = md ? get_int32_tag(md, ACAMERA_SENSOR_ORIENTATION) : -1;
		read_camera_optical_info(md, c);

		blog(LOG_INFO,
		     "android-camera: 相机[%d] id='%s'，%s（LENS_FACING=%d），等效=%dmm，多摄=%d，变焦=%.2fx-%.2fx，传感器方向=%d°",
		     n, c->id, facing_name(c->facing), c->facing, c->focal_35mm, c->logical_multi ? 1 : 0, c->zoom_min,
		     c->zoom_max, c->orientation);

		if (md)
			ACameraMetadata_free(md);
		n++;
	}

	ACameraManager_deleteCameraIdList(ids);
	return n;
}

static void log_camera_bus_state(const char *when)
{
	if (!obs_android_camera_ready()) {
		blog(LOG_WARNING,
		     "android-camera: %s 时相机权限宿主接口未注册（未调用 obs_android_set_camera_host），无法查询权限状态",
		     when);
		return;
	}
	blog(LOG_INFO, "android-camera: %s 时 CAMERA 权限=%s", when,
	     obs_android_camera_has_permission() ? "已授予" : "未授予");
}

/* ============================ c 腿：开设备、取帧、交回 ============================ */

static void set_error_key(struct camera2_source *c, const char *key, const char *const *args, size_t nargs)
{
	format_locale_args(c->last_error, sizeof(c->last_error), key, args, nargs);
}

static const char *camera_status_text(camera_status_t st)
{
	switch ((int) st) {
	case ACAMERA_OK:
		return obs_module_text("Status.Ok");
	case ACAMERA_ERROR_INVALID_PARAMETER:
		return obs_module_text("Status.InvalidParam");
	case ACAMERA_ERROR_CAMERA_DISCONNECTED:
		return obs_module_text("Status.Disconnected");
	case ACAMERA_ERROR_METADATA_NOT_FOUND:
		return obs_module_text("Status.MetadataNotFound");
	case ACAMERA_ERROR_SESSION_CLOSED:
		return obs_module_text("Status.SessionClosed");
	case ACAMERA_ERROR_INVALID_OPERATION:
		return obs_module_text("Status.InvalidOp");
	case ACAMERA_ERROR_STREAM_CONFIGURE_FAIL:
		return obs_module_text("Status.StreamConfig");
	case ACAMERA_ERROR_CAMERA_IN_USE:
		return obs_module_text("Status.InUse");
	case ACAMERA_ERROR_MAX_CAMERA_IN_USE:
		return obs_module_text("Status.MaxCameras");
	case ACAMERA_ERROR_CAMERA_DISABLED:
		return obs_module_text("Status.Disabled");
	case ACAMERA_ERROR_PERMISSION_DENIED:
		return obs_module_text("Status.PermissionDenied");
	case ACAMERA_ERROR_UNSUPPORTED_OPERATION:
		return obs_module_text("Status.UnsupportedOp");
	case ACAMERA_ERROR_NOT_ENOUGH_MEMORY:
		return obs_module_text("Status.NotEnoughMemory");
	case ACAMERA_ERROR_CAMERA_DEVICE:
		return obs_module_text("Status.CameraError");
	case ACAMERA_ERROR_CAMERA_SERVICE:
		return obs_module_text("Status.ServiceError");
	case ACAMERA_ERROR_UNKNOWN:
	default:
		return obs_module_text("Status.UnknownError");
	}
}

/* 一次读全一台相机的能力（尺寸表 + AE 帧率表 + 帧率算不算会话参数）。三条头注释级别的
 * 事实决定了这段的形状：
 *   ① 尺寸表的元组顺序是 (format, width, height, isInput)：声明行
 *      NdkCameraMetadataTags.h:4380 就写着 int32[n*4]，注释原话 "The configurations are
 *      listed as (format, width, height, input?) tuples"。隔壁
 *      ACAMERA_SCALER_AVAILABLE_RECOMMENDED_STREAM_CONFIGURATIONS 是 int32[n*5] 且顺序
 *      **不一样**（示例伪代码是 width,height,format,isInput,usecase，:4554-4558）
 *      —— 照那边的偏移读这张表，会得到一组张冠李戴的尺寸。
 *   ② AImageReader 的尺寸要是不在这张表里，设备会自己圆整到 1080p 以下
 *      （NdkCameraDevice.h:500-502）。所以"写死 1280x720"在部分机型上根本出不来 720p，
 *      症状还是"选了大的却出个小的"这种比报错难查的。⇒ 这张表既是候选清单也是**校验表**：
 *      d 腿的属性只从表里列档，开采集前再拿表验一遍，表外的一律退回自动。
 *   ③ 帧率表是 int32[2*n]（NdkCameraMetadataTags.h:1403）。头里承诺 LIMITED 以上、非 NIR
 *      滤色阵列的机型一定给 (min,max) 和 (max,max) 两条，且 min<=15、max=最大 YUV 档的
 *      帧率上限（同文件 :1389-1401）—— 那是**设备**的义务，我们照样只照读到的列，
 *      不硬编 30/60。 */
static void caps_add_size(struct camera2_caps *caps, int32_t w, int32_t h)
{
	for (int i = 0; i < caps->num_sizes; i++)
		if (caps->w[i] == w && caps->h[i] == h)
			return; // 同一档会被多个 format 重复列出来，去重后属性页才不是一长串重复
	if (caps->num_sizes >= MAX_SIZES)
		return;
	caps->w[caps->num_sizes] = w;
	caps->h[caps->num_sizes] = h;
	caps->num_sizes++;
}

static void caps_add_fps(struct camera2_caps *caps, int32_t lo, int32_t hi)
{
	if (lo <= 0 || hi <= 0 || lo > hi)
		return; // 怪值不进清单：宁可少一档，也不给一档"挑上就必然配不出会话"的
	for (int i = 0; i < caps->num_fps; i++)
		if (caps->fps_lo[i] == lo && caps->fps_hi[i] == hi)
			return;
	if (caps->num_fps >= MAX_FPS_RANGES)
		return;
	caps->fps_lo[caps->num_fps] = lo;
	caps->fps_hi[caps->num_fps] = hi;
	caps->num_fps++;
}

static void caps_add_hs(struct camera2_caps *caps, int32_t w, int32_t h, int32_t lo, int32_t hi)
{
	if (w <= 0 || h <= 0 || lo <= 0 || hi < 60 || lo > hi)
		return;
	for (int i = 0; i < caps->num_hs; i++)
		if (caps->hs[i].w == w && caps->hs[i].h == h && caps->hs[i].fps_lo == lo && caps->hs[i].fps_hi == hi)
			return;
	if (caps->num_hs >= MAX_HS_CONFIGS)
		return;
	caps->hs[caps->num_hs].w = w;
	caps->hs[caps->num_hs].h = h;
	caps->hs[caps->num_hs].fps_lo = lo;
	caps->hs[caps->num_hs].fps_hi = hi;
	caps->num_hs++;
}

static bool read_camera_caps(ACameraManager *manager, const struct camera2_info *cam, struct camera2_caps *caps)
{
	memset(caps, 0, sizeof(*caps));
	if (!manager || !cam || !cam->raw[0])
		return false;

	ACameraMetadata *md = NULL;
	if (ACameraManager_getCameraCharacteristics(manager, cam->raw, &md) != ACAMERA_OK || !md) {
		blog(LOG_WARNING, "android-camera: 无法读取相机 '%s' 的静态特性，无法获取分辨率和帧率列表", cam->id);
		return false;
	}

	ACameraMetadata_const_entry e;
	if (ACameraMetadata_getConstEntry(md, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &e) == ACAMERA_OK) {
		if (e.type == ACAMERA_TYPE_INT32 && e.data.i32 && e.count >= 4 && (e.count % 4) == 0) {
			int overflowed = 0;
			for (uint32_t i = 0; i + 3 < e.count; i += 4) {
				if (e.data.i32[i + 0] != AIMAGE_FORMAT_YUV_420_888)
					continue;
				if (e.data.i32[i + 3] != ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT)
					continue;
				const int32_t w = e.data.i32[i + 1];
				const int32_t h = e.data.i32[i + 2];
				if (w <= 0 || h <= 0)
					continue; // 头里说 (0,0) 是合法占位项："All non-(0,0) sizes will have non-zero..."
				if (caps->num_sizes >= MAX_SIZES)
					overflowed++;
				else
					caps_add_size(caps, w, h);
			}
			if (overflowed)
				blog(LOG_WARNING, "android-camera: 相机 '%s' 有 %d 种分辨率超出上限 MAX_SIZES=%d，已截断",
				     cam->id, overflowed, MAX_SIZES);
		} else {
			blog(LOG_WARNING, "android-camera: 相机 '%s' 的流配置元数据格式异常（type=%d，count=%u）",
			     cam->id, (int) e.type, (unsigned) e.count);
		}
	} else {
		blog(LOG_WARNING, "android-camera: 相机 '%s' 缺少 SCALER_AVAILABLE_STREAM_CONFIGURATIONS", cam->id);
	}

	/* 面积从大到小排：自动档要的就是"最大的那一档"，属性页把高像素放前面也符合直觉。
	 * 表最多 32 条，插入排序足够，不为此引一个 qsort 的比较函数。 */
	for (int i = 1; i < caps->num_sizes; i++) {
		const int32_t w = caps->w[i], h = caps->h[i];
		const int64_t area = (int64_t) w * (int64_t) h;
		int j = i - 1;
		while (j >= 0 && (int64_t) caps->w[j] * (int64_t) caps->h[j] < area) {
			caps->w[j + 1] = caps->w[j];
			caps->h[j + 1] = caps->h[j];
			j--;
		}
		caps->w[j + 1] = w;
		caps->h[j + 1] = h;
	}

	if (ACameraMetadata_getConstEntry(md, ACAMERA_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, &e) == ACAMERA_OK) {
		if (e.type == ACAMERA_TYPE_INT32 && e.data.i32 && e.count >= 2 && (e.count % 2) == 0) {
			for (uint32_t i = 0; i + 1 < e.count; i += 2)
				caps_add_fps(caps, e.data.i32[i], e.data.i32[i + 1]);
		} else {
			blog(LOG_WARNING, "android-camera: 相机 '%s' 的 AE 帧率表格式异常（type=%d，count=%u）", cam->id,
			     (int) e.type, (unsigned) e.count);
		}
	}

	/* 区间按 (hi, lo) 从小到大排：属性页里这就是一列"从慢到快"，而不是各机型自己给的那个乱序。 */
	for (int i = 1; i < caps->num_fps; i++) {
		const int32_t lo = caps->fps_lo[i], hi = caps->fps_hi[i];
		int j = i - 1;
		while (j >= 0 && (caps->fps_hi[j] > hi || (caps->fps_hi[j] == hi && caps->fps_lo[j] > lo))) {
			caps->fps_hi[j + 1] = caps->fps_hi[j];
			caps->fps_lo[j + 1] = caps->fps_lo[j];
			j--;
		}
		caps->fps_hi[j + 1] = hi;
		caps->fps_lo[j + 1] = lo;
	}

	/* 帧率能不能当**会话参数**下发，只看设备自己给的这张清单（int32[n]，:4079）：
	 * 清单里没有还硬塞，createCaptureSessionWithSessionParameters 就是白失败一次。 */
	if (ACameraMetadata_getConstEntry(md, ACAMERA_REQUEST_AVAILABLE_SESSION_KEYS, &e) == ACAMERA_OK &&
	    e.type == ACAMERA_TYPE_INT32 && e.data.i32) {
		for (uint32_t i = 0; i < e.count; i++)
			if (e.data.i32[i] == (int32_t) ACAMERA_CONTROL_AE_TARGET_FPS_RANGE)
				caps->fps_is_session_key = true;
	}

	ACameraMetadata_free(md);

	/* 高速录像配置表经 Java Camera2 StreamConfigurationMap 查询（NDK 未暴露高速会话 tag）。 */
	if (obs_android_camera_high_speed_ready()) {
		int32_t quads[MAX_HS_CONFIGS * 4];
		const int n_hs = obs_android_camera_get_high_speed_configs(cam->raw, quads, MAX_HS_CONFIGS);
		for (int i = 0; i < n_hs; i++)
			caps_add_hs(caps, quads[i * 4 + 0], quads[i * 4 + 1], quads[i * 4 + 2], quads[i * 4 + 3]);
		for (int i = 1; i < caps->num_hs; i++) {
			const struct camera2_hs_cfg cur = caps->hs[i];
			int j = i - 1;
			while (j >= 0 && (caps->hs[j].fps_hi > cur.fps_hi ||
					  (caps->hs[j].fps_hi == cur.fps_hi && caps->hs[j].fps_lo > cur.fps_lo))) {
				caps->hs[j + 1] = caps->hs[j];
				j--;
			}
			caps->hs[j + 1] = cur;
		}
	}

	blog(LOG_INFO,
	     "android-camera: 相机 '%s' 支持 %d 种 YUV_420_888 分辨率（最大 %dx%d）、%d 组 AE 帧率范围、%d 组高速档位，"
	     "AE_TARGET_FPS_RANGE %s会话参数",
	     cam->id, caps->num_sizes, caps->num_sizes ? (int) caps->w[0] : 0, caps->num_sizes ? (int) caps->h[0] : 0,
	     caps->num_fps, caps->num_hs, caps->fps_is_session_key ? "支持" : "不支持");
	return true;
}

/* 自动档的尺寸：<= CAP_MAX_* 里面积最大的一档；一档都没有就退回表里最大的那条并 WARNING。
 * 表已按面积排好，所以第一个满足上限的就是答案。 */
static bool caps_pick_auto_size(const struct camera2_caps *caps, int32_t *out_w, int32_t *out_h)
{
	for (int i = 0; i < caps->num_sizes; i++) {
		if (caps->w[i] <= CAP_MAX_WIDTH && caps->h[i] <= CAP_MAX_HEIGHT) {
			*out_w = caps->w[i];
			*out_h = caps->h[i];
			return true;
		}
	}
	if (caps->num_sizes > 0) {
		*out_w = caps->w[0];
		*out_h = caps->h[0];
		return true;
	}
	return false;
}

static int32_t fps_abs_diff(int32_t a, int32_t b)
{
	return a >= b ? (a - b) : (b - a);
}

/* 自动档的帧率：优先选择上限最接近目标画布帧率（target_fps）的一档。
 * 比较顺序：
 *   1. |fps_hi - target_fps| 越小越好；
 *   2. 距离相同时优先 fps_hi >= target_fps（宁可略高于画布帧率也不欠帧）；
 *   3. fps_hi 相同时优先 fps_lo 更高（例如 (30,30) 优于 (10,30)，固定帧率优于宽 AE 区间）。 */
static bool caps_pick_auto_fps(const struct camera2_caps *caps, int32_t target_fps, int32_t *out_lo, int32_t *out_hi)
{
	if (target_fps <= 0)
		target_fps = 30;
	int best = -1;
	int32_t best_diff = 0;
	for (int i = 0; i < caps->num_fps; i++) {
		const int32_t hi = caps->fps_hi[i];
		const int32_t lo = caps->fps_lo[i];
		const int32_t diff = fps_abs_diff(hi, target_fps);
		bool better = false;
		if (best < 0) {
			better = true;
		} else if (diff != best_diff) {
			better = diff < best_diff;
		} else {
			const bool cur_ge = hi >= target_fps;
			const bool best_ge = caps->fps_hi[best] >= target_fps;
			if (cur_ge != best_ge)
				better = cur_ge;
			else if (hi != caps->fps_hi[best])
				better = hi < caps->fps_hi[best];
			else
				better = lo > caps->fps_lo[best];
		}
		if (better) {
			best = i;
			best_diff = diff;
		}
	}
	if (best < 0)
		return false;
	*out_lo = caps->fps_lo[best];
	*out_hi = caps->fps_hi[best];
	return true;
}

static int32_t caps_max_normal_fps(const struct camera2_caps *caps)
{
	int32_t max_hi = 0;
	for (int i = 0; i < caps->num_fps; i++) {
		if (caps->fps_hi[i] > max_hi)
			max_hi = caps->fps_hi[i];
	}
	return max_hi;
}

static bool caps_has_size(const struct camera2_caps *caps, int32_t w, int32_t h)
{
	for (int i = 0; i < caps->num_sizes; i++)
		if (caps->w[i] == w && caps->h[i] == h)
			return true;
	return false;
}

static bool caps_has_fps(const struct camera2_caps *caps, int32_t lo, int32_t hi)
{
	for (int i = 0; i < caps->num_fps; i++)
		if (caps->fps_lo[i] == lo && caps->fps_hi[i] == hi)
			return true;
	return false;
}

static bool caps_has_high_speed(const struct camera2_caps *caps, int32_t w, int32_t h, int32_t lo, int32_t hi)
{
	for (int i = 0; i < caps->num_hs; i++)
		if (caps->hs[i].w == w && caps->hs[i].h == h && caps->hs[i].fps_lo == lo && caps->hs[i].fps_hi == hi)
			return true;
	return false;
}

/* 自动高速档位（仅在普通模式最高帧率低于画布帧率时调用）：
 *   1. 优先能覆盖画布帧率（fps_hi >= target_fps）的档位，其中取最接近 target_fps（fps_hi 最小）的一档；
 *   2. 若高速档位也全都低于 target_fps，则在高于 min_fps（普通模式上限）的档位里取最接近 target_fps（fps_hi 最大）的一档；
 *   3. 同上限时优先 fps_lo 更高（固定帧率优于可变区间）。 */
static bool caps_pick_auto_high_speed(const struct camera2_caps *caps, int32_t w, int32_t h, int32_t target_fps,
				      int32_t min_fps, int32_t *out_lo, int32_t *out_hi)
{
	int best = -1;
	for (int i = 0; i < caps->num_hs; i++) {
		if (caps->hs[i].w != w || caps->hs[i].h != h)
			continue;
		const int32_t hi = caps->hs[i].fps_hi;
		const int32_t lo = caps->hs[i].fps_lo;
		if (hi <= min_fps)
			continue;
		bool better = false;
		if (best < 0) {
			better = true;
		} else {
			const int32_t best_hi = caps->hs[best].fps_hi;
			const bool cur_ge = hi >= target_fps;
			const bool best_ge = best_hi >= target_fps;
			if (cur_ge != best_ge)
				better = cur_ge;
			else if (hi != best_hi)
				better = cur_ge ? (hi < best_hi) : (hi > best_hi);
			else
				better = lo > caps->hs[best].fps_lo;
		}
		if (better)
			best = i;
	}
	if (best < 0)
		return false;
	*out_lo = caps->hs[best].fps_lo;
	*out_hi = caps->hs[best].fps_hi;
	return true;
}

static int32_t obs_canvas_target_fps(void)
{
	struct obs_video_info ovi;
	if (!obs_get_video_info(&ovi) || ovi.fps_den == 0)
		return 30;
	const uint32_t fps = (ovi.fps_num + ovi.fps_den / 2) / ovi.fps_den;
	return fps > 0 ? (int32_t)fps : 30;
}

struct camera2_capture_plan {
	int32_t auto_w, auto_h;
	int32_t width, height;
	int32_t normal_lo, normal_hi;
	int32_t high_lo, high_hi;
	bool size_fallback;
	bool normal_fps_fallback;
};

static struct camera2_capture_plan resolve_capture_plan(const struct camera2_caps *caps, int32_t want_w,
						       int32_t want_h, int32_t want_lo, int32_t want_hi,
						       int32_t canvas_fps, bool allow_high_speed)
{
	struct camera2_capture_plan plan = {0};
	if (!caps_pick_auto_size(caps, &plan.auto_w, &plan.auto_h))
		return plan;

	const bool explicit_size = want_w > 0 && want_h > 0;
	const bool use_requested_size = explicit_size && caps_has_size(caps, want_w, want_h);
	plan.width = use_requested_size ? want_w : plan.auto_w;
	plan.height = use_requested_size ? want_h : plan.auto_h;
	plan.size_fallback = explicit_size && !use_requested_size;

	const bool explicit_fps = want_lo > 0 && want_hi > 0;
	if (explicit_fps && caps_has_fps(caps, want_lo, want_hi)) {
		plan.normal_lo = want_lo;
		plan.normal_hi = want_hi;
		return plan;
	}

	caps_pick_auto_fps(caps, canvas_fps, &plan.normal_lo, &plan.normal_hi);
	plan.normal_fps_fallback = explicit_fps;
	if (allow_high_speed) {
		if (explicit_fps && caps_has_high_speed(caps, plan.width, plan.height, want_lo, want_hi)) {
			plan.high_lo = want_lo;
			plan.high_hi = want_hi;
		} else if (!explicit_fps) {
			const int32_t max_normal_hi = caps_max_normal_fps(caps);
			if (canvas_fps > max_normal_hi)
				caps_pick_auto_high_speed(caps, plan.width, plan.height, canvas_fps, max_normal_hi,
							  &plan.high_lo, &plan.high_hi);
		}
	}
	return plan;
}

/* 定下这次要开哪台。设置里存的是**洗过的** id（属性下拉的值），所以要拿它去对清单里的 id，
 * 再用配上的那条 raw 去开设备 —— 不这么绕一刀的话，要么开着个不存在的 id，要么把
 * 不受控字符串直接递进 NDK。 */
static bool choose_camera(ACameraManager *manager, const char *camera_id, int facing_pref, struct camera2_info *out,
			  struct camera2_source *capture)
{
	if (!manager)
		return false;
	struct camera2_info cams[MAX_CAMERAS];
	const int n = enum_cameras(manager, cams, MAX_CAMERAS);
	if (n <= 0) {
		if (capture)
			set_error_key(capture, "Err.NoCameras", NULL, 0);
		return false;
	}

	if (camera_id[0]) {
		for (int i = 0; i < n; i++) {
			if (strcmp(cams[i].id, camera_id) == 0) {
				*out = cams[i];
				return true;
			}
		}
		if (capture)
			blog(LOG_WARNING, "android-camera: 配置的相机 '%s' 不在当前相机列表中，将按朝向偏好选择", camera_id);
	}

	for (int i = 0; i < n; i++) {
		if (facing_pref < 0 || cams[i].facing == facing_pref) {
			*out = cams[i];
			return true;
		}
	}

	if (capture)
		blog(LOG_WARNING, "android-camera: 未找到朝向=%d 的相机，已回退到首台相机 '%s'", facing_pref, cams[0].id);
	*out = cams[0];
	return true;
}

static void drop_frame(struct camera2_source *c, const char *why, int32_t v1, int32_t v2)
{
	c->frames_dropped++;
	if (c->frames_dropped <= 5)
		blog(LOG_WARNING, "android-camera: 丢帧：%s（%d,%d）", why, (int) v1, (int) v2);
}

/* 扫一个平面（或平面里的一路色度）的 min/max/avg。px 是 pixelStride：Y 与平面式色度取 1，
 * 交织 UV 里取 2（U 在偶字节、V 在奇字节，起点差 1）。
 * 这件事只为一条判据服务：预览全黑时，"设备给的就是纯色帧"和"我们把有内容的帧转换错了"
 * 在日志里长得一模一样，只能靠字节统计分开 —— 前者 Y 的 min==max，后者 Y 有分布而画面仍黑。
 * 只在打里程碑日志的那几帧跑。 */
static void scan_plane(const uint8_t *p, int32_t row, int32_t w, int32_t h, int32_t px, uint8_t *mn, uint8_t *mx,
		       double *avg)
{
	uint8_t lo = 255, hi = 0;
	unsigned long long sum = 0;
	unsigned long long n = 0;

	for (int32_t r = 0; r < h; r++) {
		const uint8_t *q = p + (size_t) r * (size_t) row;
		for (int32_t x = 0; x < w; x++) {
			const uint8_t v = q[(size_t) x * (size_t) px];
			if (v < lo)
				lo = v;
			if (v > hi)
				hi = v;
			sum += v;
			n++;
		}
	}
	*mn = lo;
	*mx = hi;
	*avg = n ? (double) sum / (double) n : 0.0;
}

/* AImage plane lengths can stop at the last sample without including row padding. */
static bool crop_plane(int length, int row_stride, int pixel_stride, int left, int top, int width, int height,
		       size_t *offset)
{
	if (length <= 0 || row_stride <= 0 || pixel_stride <= 0 || left < 0 || top < 0 || width <= 0 || height <= 0)
		return false;

	const uint64_t column = (uint64_t)left * pixel_stride;
	const uint64_t row_end = column + (uint64_t)(width - 1) * pixel_stride + 1;
	const uint64_t last_end = ((uint64_t)top + height - 1) * row_stride + row_end;
	if (row_end > (uint64_t)row_stride || last_end > (uint64_t)length)
		return false;

	if (offset)
		*offset = (size_t)((uint64_t)top * row_stride + column);
	return true;
}

enum camera2_chroma_layout {
	CAMERA2_CHROMA_PLANAR,
	CAMERA2_CHROMA_NV12,
	CAMERA2_CHROMA_NV21,
	CAMERA2_CHROMA_STRIDED,
};

static const char *const camera2_chroma_layout_names[] = {
	[CAMERA2_CHROMA_PLANAR] = "planar",
	[CAMERA2_CHROMA_NV12] = "NV12",
	[CAMERA2_CHROMA_NV21] = "NV21",
	[CAMERA2_CHROMA_STRIDED] = "strided U/V",
};

static enum camera2_chroma_layout camera2_chroma_layout(const uint8_t *u, const uint8_t *v, size_t u_size,
							 size_t v_size, int u_row, int v_row, int u_px, int v_px)
{
	if (u_px == 1 && v_px == 1)
		return CAMERA2_CHROMA_PLANAR;
	if (u_px != 2 || v_px != 2 || u_row != v_row)
		return CAMERA2_CHROMA_STRIDED;

	/* AImage planes 1 and 2 are Cb and Cr. A shared interleaved row has
	 * overlapping views one byte apart. Pixel stride 2 alone is ambiguous. */
	const uintptr_t u_addr = (uintptr_t)u;
	const uintptr_t v_addr = (uintptr_t)v;
	if (v_addr > u_addr && v_addr - u_addr == 1 && u_size > 1)
		return CAMERA2_CHROMA_NV12;
	if (u_addr > v_addr && u_addr - v_addr == 1 && v_size > 1)
		return CAMERA2_CHROMA_NV21;
	return CAMERA2_CHROMA_STRIDED;
}

static void pack_uv(uint8_t *dst, const uint8_t *u, const uint8_t *v, int u_row, int v_row, int u_px, int v_px,
		    int width, int height)
{
	for (int row = 0; row < height; row++) {
		for (int col = 0; col < width; col++) {
			dst[2 * col] = u[col * u_px];
			dst[2 * col + 1] = v[col * v_px];
		}
		dst += 2 * width;
		if (row + 1 < height) {
			u += u_row;
			v += v_row;
		}
	}
}

static media_status_t (*get_image_dataspace)(const AImage *, int32_t *);
static pthread_once_t image_dataspace_once = PTHREAD_ONCE_INIT;

static void load_image_dataspace(void)
{
	/* AImage_getDataSpace was introduced in API 34. */
	get_image_dataspace = (media_status_t(*)(const AImage *, int32_t *))dlsym(RTLD_DEFAULT, "AImage_getDataSpace");
}

static void camera2_frame_color(int32_t dataspace, enum video_colorspace *cs, enum video_range_type *range)
{
	/* Camera2 defaults to JFIF (Rec. 601 matrix, full range) for YUV_420_888. */
	if (*cs == VIDEO_CS_DEFAULT)
		*cs = (dataspace & ADATASPACE_STANDARD_MASK) == ADATASPACE_STANDARD_BT709 ? VIDEO_CS_709 : VIDEO_CS_601;
	if (*range == VIDEO_RANGE_DEFAULT)
		*range = (dataspace & ADATASPACE_RANGE_MASK) == ADATASPACE_RANGE_LIMITED ? VIDEO_RANGE_PARTIAL
										     : VIDEO_RANGE_FULL;
}

static void push_frame(struct camera2_source *c, obs_source_t *src, AImage *image)
{
	struct obs_source_frame out = {0};
	int32_t fw = 0, fh = 0, planes = 0;
	int32_t y_row = 0, u_row = 0, v_row = 0, u_px = 0, v_px = 0;
	uint8_t *y = NULL, *u = NULL, *v = NULL;
	int y_len = 0, u_len = 0, v_len = 0;
	AImageCropRect crop = {0};

	bool meta_ok = (AImage_getWidth(image, &fw) == AMEDIA_OK) && (AImage_getHeight(image, &fh) == AMEDIA_OK) &&
		       (AImage_getNumberOfPlanes(image, &planes) == AMEDIA_OK) && (AImage_getCropRect(image, &crop) == AMEDIA_OK) &&
		       (AImage_getPlaneData(image, 0, &y, &y_len) == AMEDIA_OK) &&
		       (AImage_getPlaneRowStride(image, 0, &y_row) == AMEDIA_OK) &&
		       (AImage_getPlaneData(image, 1, &u, &u_len) == AMEDIA_OK) &&
		       (AImage_getPlaneRowStride(image, 1, &u_row) == AMEDIA_OK) &&
		       (AImage_getPlanePixelStride(image, 1, &u_px) == AMEDIA_OK) &&
		       (AImage_getPlaneData(image, 2, &v, &v_len) == AMEDIA_OK) &&
		       (AImage_getPlaneRowStride(image, 2, &v_row) == AMEDIA_OK) &&
		       (AImage_getPlanePixelStride(image, 2, &v_px) == AMEDIA_OK);
	if (!meta_ok || planes != 3 || fw <= 0 || fh <= 0 || !y || !u || !v) {
		drop_frame(c, "读 AImage 元数据失败或平面数不是 3", fw, planes);
		return;
	}

	/* 裁剪矩形夹进真实尺寸，并保证宽高为偶（YUV 4:2:0 + libobs 的 NV12 纹理都要求 2 对齐，
	 * graphics.c:2921 那句报错就是给这件事兜底的）。 */
	int32_t l = crop.left, t = crop.top;
	int32_t cw = crop.right - l, ch = crop.bottom - t;
	if (l < 0) {
		cw += l;
		l = 0;
	}
	if (t < 0) {
		ch += t;
		t = 0;
	}
	if (l + cw > fw)
		cw = fw - l;
	if (t + ch > fh)
		ch = fh - t;
	cw &= ~1;
	ch &= ~1;
	if (cw <= 0 || ch <= 0) {
		drop_frame(c, "裁剪矩形与帧尺寸不相交", crop.right, crop.bottom);
		return;
	}

	const int32_t half_cw = cw / 2, half_ch = ch / 2;
	size_t y_base, u_base, v_base;
	if (!crop_plane(y_len, y_row, 1, l, t, cw, ch, &y_base)) {
		drop_frame(c, "Y 平面按裁剪后不够读", y_row, y_len);
		return;
	}
	if (!crop_plane(u_len, u_row, u_px, l / 2, t / 2, half_cw, half_ch, &u_base) ||
	    !crop_plane(v_len, v_row, v_px, l / 2, t / 2, half_cw, half_ch, &v_base)) {
		drop_frame(c, "色度平面行距、步长或长度无效", u_px, v_px);
		return;
	}

	uint8_t *cb = u + u_base;
	uint8_t *cr = v + v_base;
	const enum camera2_chroma_layout layout =
		camera2_chroma_layout(cb, cr, (size_t)u_len - u_base, (size_t)v_len - v_base, u_row, v_row, u_px, v_px);

	out.data[0] = y + y_base;
	out.linesize[0] = (uint32_t)y_row;
	out.data[1] = cb;
	out.linesize[1] = (uint32_t)u_row;
	const bool planar = layout == CAMERA2_CHROMA_PLANAR;
	bool packed = false;
	if (planar) {
		out.format = VIDEO_FORMAT_I420;
		out.data[2] = cr;
		out.linesize[2] = (uint32_t)v_row;
	} else {
		out.format = VIDEO_FORMAT_NV12;
		/* The Cb view may end at its last Cb sample, before the final Cr byte. */
		if (layout != CAMERA2_CHROMA_NV12 ||
		    !crop_plane(u_len, u_row, 1, 2 * (l / 2), t / 2, cw, half_ch, NULL)) {
			const size_t size = (size_t)cw * half_ch;
			if (size > c->chroma_capacity) {
				c->chroma = brealloc(c->chroma, size);
				c->chroma_capacity = size;
			}
			pack_uv(c->chroma, cb, cr, u_row, v_row, u_px, v_px, half_cw, half_ch);
			out.data[1] = c->chroma;
			out.linesize[1] = (uint32_t)cw;
			packed = true;
		}
	}

	out.width = (uint32_t)cw;
	out.height = (uint32_t)ch;
	out.timestamp = os_gettime_ns();
	int32_t dataspace = ADATASPACE_UNKNOWN;
	if (get_image_dataspace && get_image_dataspace(image, &dataspace) != AMEDIA_OK)
		dataspace = ADATASPACE_UNKNOWN;
	enum video_colorspace cs = (enum video_colorspace)os_atomic_load_long(&c->color_space_pref);
	enum video_range_type range = (enum video_range_type)os_atomic_load_long(&c->color_range_pref);
	camera2_frame_color(dataspace, &cs, &range);
	out.full_range = range == VIDEO_RANGE_FULL;
	out.trc = VIDEO_TRC_SRGB;
	if (!video_format_get_parameters_for_format(cs, range, out.format, out.color_matrix,
						    out.color_range_min, out.color_range_max)) {
		drop_frame(c, "无法获取相机色彩矩阵", cs, out.format);
		return;
	}

	/* src 是回调在进入工作区时取的强引用，不是 c->source：c->source 只在源存活期间有效，
	 * 而这条线程可能活过源销毁（见 reader-ctx.h）。 */
	os_atomic_set_long(&c->cpu_width, (long)out.width);
	os_atomic_set_long(&c->cpu_height, (long)out.height);
	obs_source_output_video(src, &out);

	c->frames_out++;
	os_atomic_inc_long(&c->frame_seq); // f 腿看门狗读它，见 struct 上那段
	if (c->frames_out == 1)
		/* 属性页那句状态是"打开对话框那一刻"的快照，改完档位它自己不会变。第一帧到手时主动刷一次，
		 * 用户当场就看得到"我挑的那档真出来了没有"。就这一次，不租定时器：get_properties 要重数
		 * 相机、重读能力表。这里是 reader 那条回调线程，而该函数只是发一个信号
		 * （obs-source.c:1129-1135），真去建属性对象的是 UI 线程；仓内先例是 linux-v4l2 在
		 * 设备热插拔回调里刷（v4l2-input.c:739、:760）。 */
		obs_source_update_properties(src);

	if (c->frames_out == 1 || (c->frames_out % 300) == 0) {
		uint8_t ymn, ymx, umn, umx, vmn, vmx;
		double yavg, uavg, vavg;
		blog(LOG_INFO,
		     "android-camera: 第 %llu 帧（输出=%ux%u，fmt=%s，行距 Y=%u/U=%u，裁剪=(%d,%d,%d,%d)，原始=%dx%d，色彩=%s/%s，dataspace=0x%08x，chroma_layout=%s，Cb/Cr row=%d/%d pixel=%d/%d）",
		     (unsigned long long)c->frames_out, (unsigned)cw, (unsigned)ch,
		     planar ? "I420" : packed ? "NV12 (repacked)" : "NV12", out.linesize[0], out.linesize[1],
		     crop.left, crop.top, crop.right, crop.bottom, fw, fh, cs == VIDEO_CS_601 ? "Rec.601" : "Rec.709",
		     out.full_range ? "Full" : "Limited", (unsigned int)dataspace, camera2_chroma_layout_names[layout],
		     u_row, v_row, u_px, v_px);

		scan_plane(out.data[0], y_row, cw, ch, 1, &ymn, &ymx, &yavg);
		scan_plane(out.data[1], out.linesize[1], half_cw, half_ch, planar ? 1 : 2, &umn, &umx, &uavg);
		scan_plane(planar ? out.data[2] : out.data[1] + 1, planar ? v_row : (int32_t)out.linesize[1],
			   half_cw, half_ch, planar ? 1 : 2, &vmn, &vmx, &vavg);
		blog(LOG_INFO,
		     "android-camera: 第 %llu 帧像素统计：Y=[%u,%u] 均值=%.1f | U=[%u,%u] 均值=%.1f | V=[%u,%u] 均值=%.1f",
		     (unsigned long long) c->frames_out, (unsigned) ymn, (unsigned) ymx, yavg, (unsigned) umn,
		     (unsigned) umx, uavg, (unsigned) vmn, (unsigned) vmx, vavg);
	}
}

static void camera2_on_frame(void *owner, obs_source_t *src, AImage *image)
{
	push_frame((struct camera2_source *)owner, src, image);
}

static void camera2_on_acquire_error(void *owner, media_status_t st)
{
	UNUSED_PARAMETER(owner);
	if (st != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE)
		blog(LOG_WARNING, "android-camera: acquireLatestImage 失败 media_status=%d", (int) st);
}

/* 设备与会话的回调：c 腿一律**不碰 source 指针**，context 传 NULL，只留一条日志。
 * 原因不是洁癖 —— 这些回调跑在相机框架的线程上，而 deactivate/destroy 可能在同一瞬间
 * 走完 close 并 bfree(data)。把 c 带进回调就等于自己造一个 use-after-free。
 * f 腿落地的答案是"**回调仍然只报日志，恢复由视频线程那侧量出来**"（见 camera2_video_tick 里
 * 那段失联看门狗）：头里没有一个 unregister 接口，能依靠的只有"ACameraDevice_close 返回后不该再有
 * 回调"这一条，而那要是不成立就是崩在一个已复用的堆块上 —— 拿日志换稳定性是划算的。
 * 代价说清楚：撞上失联后最多 FRAME_STALL_NS（这里定的 2 秒）才恢复，不是即时。 */
static void on_device_disconnected(void *context, ACameraDevice *device)
{
	UNUSED_PARAMETER(context);
	UNUSED_PARAMETER(device);
	blog(LOG_WARNING,
	     "android-camera: 相机设备已断开（可能被其他应用占用或受系统策略限制），看门狗将在 %u ms 内尝试重连",
	     (unsigned)(FRAME_STALL_NS / 1000000ULL));
}

/* error 的取值：NdkCameraDevice.h:119-125 只给了五个 @see，指向 Java 的
 * CameraDevice.StateCallback.ERROR_CAMERA_IN_USE / MAX_CAMERAS_IN_USE / CAMERA_DISABLED /
 * CAMERA_DEVICE / CAMERA_SERVICE（NDK 侧没有对应枚举，数值沿用 Java 那边：1/2/3/4/5）。
 * 所以这串数字是"照 Java 文档解释"，不是从这份 NDK 头里读出来的 —— 真机上第一次撞上时要以日志为准复核。 */
static void on_device_error(void *context, ACameraDevice *device, int error)
{
	UNUSED_PARAMETER(context);
	UNUSED_PARAMETER(device);
	blog(LOG_WARNING,
	     "android-camera: 相机设备发生错误 error=%d（1=被占用，2=超出并发上限，3=被系统禁用，4=设备错误，5=相机服务错误）",
	     error);
}

static void on_session_closed(void *context, ACameraCaptureSession *session)
{
	UNUSED_PARAMETER(context);
	UNUSED_PARAMETER(session);
	blog(LOG_INFO, "android-camera: 采集会话已关闭");
}

static void on_session_ready(void *context, ACameraCaptureSession *session)
{
	UNUSED_PARAMETER(context);
	UNUSED_PARAMETER(session);
}

static void on_session_active(void *context, ACameraCaptureSession *session)
{
	UNUSED_PARAMETER(context);
	UNUSED_PARAMETER(session);
}

/* ============================ GPU 零拷贝直通判定与渲染 ============================ */

static const char *gpu_format_name(int32_t fmt)
{
	switch (fmt) {
	case AIMAGE_FORMAT_PRIVATE:
		return "PRIVATE";
	case AIMAGE_FORMAT_YUV_420_888:
		return "YUV_420_888(GPU)";
	default:
		return "UNKNOWN";
	}
}

static bool android_camera_gpu_supported(void)
{
	static pthread_mutex_t probe_mx = PTHREAD_MUTEX_INITIALIZER;
	static bool probed = false;
	static bool supported = false;

	pthread_mutex_lock(&probe_mx);
	if (!probed) {
		struct obs_video_info ovi;
		if (obs_get_video_info(&ovi)) {
			probed = true;
			obs_enter_graphics();
			gs_android_external_texture_t *probe = gs_android_external_texture_create(4, 4);
			if (probe) {
				gs_android_external_texture_destroy(probe);
				supported = true;
			}
			obs_leave_graphics();
			if (!supported)
				blog(LOG_WARNING,
				     "android-camera: 设备不支持 Android GPU External Texture 互操作，将使用 CPU 路径");
		}
	}
	const bool ok = supported;
	pthread_mutex_unlock(&probe_mx);
	return ok;
}

static void check_async_filter_cb(obs_source_t *parent, obs_source_t *filter, void *param)
{
	UNUSED_PARAMETER(parent);
	bool *found = param;
	if (*found || !obs_source_enabled(filter))
		return;
	const uint32_t flags = obs_source_get_output_flags(filter);
	if ((flags & OBS_SOURCE_ASYNC) != 0 && (flags & OBS_SOURCE_VIDEO) != 0)
		*found = true;
}

static bool has_active_async_video_filter(obs_source_t *source)
{
	if (!source)
		return false;
	bool found = false;
	obs_source_enum_filters(source, check_async_filter_cb, &found);
	return found;
}

static bool has_deinterlacing(const obs_source_t *source)
{
	return source && obs_source_get_deinterlace_mode(source) != OBS_DEINTERLACE_MODE_DISABLE;
}

static bool can_use_gpu_passthrough(const struct camera2_source *c, bool enabled, long color_space, long color_range)
{
	if (!enabled || color_space != VIDEO_CS_DEFAULT || color_range != VIDEO_RANGE_DEFAULT)
		return false;
	return !c || (!os_atomic_load_long(&c->gpu_disabled) && !has_deinterlacing(c->source) &&
		      !has_active_async_video_filter(c->source));
}

static bool should_use_gpu_passthrough(const struct camera2_source *c)
{
	return can_use_gpu_passthrough(c, os_atomic_load_long(&c->gpu_passthrough_pref) != 0,
				       os_atomic_load_long(&c->color_space_pref), os_atomic_load_long(&c->color_range_pref));
}

/* 这次采集到底开没开。只问那几个句柄、不另立一个"我开着呢"的布尔位：多一个标志就是多一处
 * 会和 close_capture_locked 说不同话的地方（而 open_capture_locked 的失败分支自己走
 * close_capture_locked 收尾，"半开"这种状态留不到外面来）。 */
static bool capture_is_open(const struct camera2_source *c)
{
	return c->s.img.reader || c->s.gpu_reader || c->s.high_speed_id > 0 || c->s.device || c->s.session ||
	       c->s.request;
}

/* 看门狗重新计时。开好一次会话就挂一次 —— 首帧本来就比后续慢（AE 起来、缓冲填满），
 * 不挂的话刚开好的那次会被下一拍当成失联，白拆一遍。 */
static void arm_watchdog(struct camera2_source *c)
{
	c->last_seq = os_atomic_load_long(&c->frame_seq);
	c->last_alive_ns = os_gettime_ns();
}

static void close_capture_locked(struct camera2_source *c, const char *why)
{
	struct camera2_stream *s = &c->s;

	if (!s->img.reader && !s->gpu_reader && s->high_speed_id <= 0 && !s->device && !s->session && !s->request)
		return;

	os_atomic_set_long(&c->gpu_active, 0);
	os_atomic_set_long(&s->img.shutting_down, 1);

	if (s->high_speed_id > 0) {
		obs_android_camera_stop_high_speed(s->high_speed_id, why);
		s->high_speed_id = 0;
	}

	if (s->session) {
		const camera_status_t st = ACameraCaptureSession_stopRepeating(s->session);
		if (st != ACAMERA_OK)
			blog(LOG_WARNING, "android-camera: stopRepeating 返回 %d（%s）", (int) st, camera_status_text(st));
		/* 异步：这里返回后框架还在收尾，之后**不许再碰 session 指针**（onClosed 之后
		 * 访问它会直接崩，NdkCameraCaptureSession.h:80）。 */
		ACameraCaptureSession_close(s->session);
		s->session = NULL;
	}

	if (s->device) {
		const camera_status_t st = ACameraDevice_close(s->device);
		if (st != ACAMERA_OK)
			blog(LOG_WARNING, "android-camera: ACameraDevice_close 返回 %d（%s）", (int) st,
			     camera_status_text(st));
		s->device = NULL;
	}

	android_image_source_close(&s->img, "android-camera", 2000);

	pthread_mutex_lock(&c->gpu_mx);
	if (s->gpu_reader) {
		AImageReader_delete(s->gpu_reader);
		s->gpu_reader = NULL;
	}
	s->gpu_window = NULL;
	s->gpu_mode = false;
	s->gpu_format = 0;
	c->gpu_image = NULL;
	os_atomic_set_long(&c->gpu_received_frame, 0);
	c->gpu_width = 0;
	c->gpu_height = 0;
	c->gpu_last_render_ns = 0;
	if (c->gpu_external)
		c->gpu_external_stale = true;
	pthread_mutex_unlock(&c->gpu_mx);

	if (s->request) {
		ACaptureRequest_free(s->request);
		s->request = NULL;
	}
	if (s->session_params) {
		/* 放在 session/device 之后：头里没说建好会话之后还读不读这个 const ACaptureRequest*，
		 * 那就按"可能还在读"留到最后一步再 free。 */
		ACaptureRequest_free(s->session_params);
		s->session_params = NULL;
	}
	if (s->target) {
		ACameraOutputTarget_free(s->target);
		s->target = NULL;
	}
	if (s->output) {
		ACaptureSessionOutput_free(s->output);
		s->output = NULL;
	}
	if (s->container) {
		ACaptureSessionOutputContainer_free(s->container);
		s->container = NULL;
	}

	/* f 腿：走到这里是一次**有人要求的**关闭（deactivate / update / 面已离开 / destroy /
	 * 打开失败回退），而退避是给"开不起来"准备的。不在这儿清干净的话，
	 * 上一轮抢不过别的应用攒下的 5 秒会原样带到"回前台要重开"那一次上。 */
	c->next_retry_ns = 0;
	c->retry_ms = 0;

	blog(LOG_INFO, "android-camera: 采集已停止（原因=%s，已输出 %llu 帧，丢弃 %llu 帧）", why,
	     (unsigned long long) c->frames_out, (unsigned long long) c->frames_dropped);
}

static bool open_capture_locked(struct camera2_source *c, bool allow_gpu)
{
	struct camera2_stream *s = &c->s;
	struct camera2_info cam;

	if (!c->manager) {
		set_error_key(c, "Err.NoManager", NULL, 0);
		return false;
	}
	if (!choose_camera(c->manager, c->camera_id, c->facing_pref, &cam, c))
		return false;
	if (!cam.raw[0]) {
		const char *args[] = {cam.id};
		set_error_key(c, "Err.EmptyId", args, 1);
		return false;
	}

	if (obs_android_camera_ready() && !obs_android_camera_has_permission()) {
		set_error_key(c, "Err.NoPermission", NULL, 0);
		blog(LOG_WARNING, "android-camera: %s", c->last_error);
		return false;
	}

	c->last_error[0] = 0;

	if (!android_image_source_is_idle(&s->img)) {
		set_error_key(c, "Err.CallbackBusy", NULL, 0);
		return false;
	}

	struct camera2_caps caps;
	if (!read_camera_caps(c->manager, &cam, &caps)) {
		const char *args[] = {cam.id};
		set_error_key(c, "Err.NoCaps", args, 1);
		return false;
	}

	c->last_canvas_fps = obs_canvas_target_fps();
	const bool want_gpu = allow_gpu && should_use_gpu_passthrough(c);
	const bool allow_high_speed = want_gpu && obs_android_camera_high_speed_ready() &&
				      !os_atomic_load_long(&c->high_speed_disabled);
	const struct camera2_capture_plan plan = resolve_capture_plan(&caps, c->cap_w_pref, c->cap_h_pref, c->fps_lo_pref,
								     c->fps_hi_pref, c->last_canvas_fps, allow_high_speed);
	const int32_t w = plan.width, h = plan.height;
	if (w <= 0 || h <= 0) {
		const char *args[] = {cam.id};
		set_error_key(c, "Err.NoSizes", args, 1);
		return false;
	}
	if (plan.size_fallback)
		blog(LOG_WARNING, "android-camera: 相机 '%s' 不支持 %dx%d，已回退为 %dx%d", cam.id,
		     (int)c->cap_w_pref, (int)c->cap_h_pref, (int)w, (int)h);

	const float eff_zoom = clamp_zoom_ratio(c->zoom_ratio_pref, cam.zoom_min, cam.zoom_max);
	const bool can_zoom = cam.zoom_max > cam.zoom_min + 0.01f;
	const int32_t auto_canvas_fps = (c->fps_lo_pref == 0 && c->fps_hi_pref == 0) ? c->last_canvas_fps : 0;

	const int32_t hs_lo = plan.high_lo, hs_hi = plan.high_hi;
	if (hs_hi > 0) {
		AImageReader *reader = NULL;
		ANativeWindow *win = NULL;
		const media_status_t hrst = AImageReader_newWithUsage(
			w, h, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &reader);
		if (hrst == AMEDIA_OK && reader && AImageReader_getWindow(reader, &win) == AMEDIA_OK && win) {
			pthread_mutex_lock(&c->gpu_mx);
			s->gpu_reader = reader;
			s->gpu_window = win;
			s->gpu_mode = true;
			s->gpu_format = AIMAGE_FORMAT_PRIVATE;
			c->gpu_width = (uint32_t)w;
			c->gpu_height = (uint32_t)h;
			c->gpu_image = NULL;
			c->gpu_last_render_ns = os_gettime_ns();
			pthread_mutex_unlock(&c->gpu_mx);

			const int64_t hs_id = obs_android_camera_start_high_speed(cam.raw, win, hs_lo, hs_hi);
			if (hs_id > 0) {
				s->high_speed_id = hs_id;
				snprintf(s->camera_id, sizeof(s->camera_id), "%s", cam.raw);
				s->auto_canvas_fps = auto_canvas_fps;
				s->width = w;
				s->height = h;
				s->fps_lo = hs_lo;
				s->fps_hi = hs_hi;
				s->zoom_min = cam.zoom_min;
				s->zoom_max = cam.zoom_max;
				s->zoom_applied = eff_zoom;
				if (can_zoom && fabsf(eff_zoom - 1.0f) > 0.001f)
					obs_android_camera_set_high_speed_zoom(hs_id, eff_zoom);
				c->frames_out = 0;
				c->frames_dropped = 0;
				os_atomic_set_long(&c->gpu_fallback_pending, 0);
				os_atomic_set_long(&c->cpu_width, 0);
				os_atomic_set_long(&c->cpu_height, 0);
				obs_source_output_video(c->source, NULL);
				os_atomic_set_long(&c->gpu_active, 1);
				arm_watchdog(c);

				obs_data_t *live = obs_source_get_settings(c->source);
				if (live) {
					if (obs_data_get_int(live, "facing") != (long long)cam.facing)
						obs_data_set_int(live, "facing", cam.facing);
					obs_data_release(live);
				}

				blog(LOG_INFO,
				     "android-camera: 源 '%s' 开始采集 —— 路径=GPU直通(高速会话#%lld) 相机='%s' %s 转角=%d° "
				     "尺寸=%dx%d 帧率=%d-%d（Java异步高速桥接） 格式=PRIVATE 缓冲 maxImages=%d 画面旋转=%d°",
				     obs_source_get_name(c->source), (long long)hs_id, cam.id, facing_name(cam.facing),
				     cam.orientation, (int)w, (int)h, (int)s->fps_lo, (int)s->fps_hi, MAX_IMAGES,
				     c->rotation);

				os_atomic_set_long(&c->rotation_atomic, c->rotation);
				obs_source_set_async_rotation(c->source, c->rotation);
				return true;
			}
			blog(LOG_WARNING,
			     "android-camera: 高速会话（%dx%d @ %d-%d fps）启动失败，回退普通采集会话", (int)w,
			     (int)h, (int)hs_lo, (int)hs_hi);
			os_atomic_set_long(&c->high_speed_disabled, 1);
			close_capture_locked(c, "高速会话失败回退");
		} else {
			if (reader)
				AImageReader_delete(reader);
			blog(LOG_WARNING,
			     "android-camera: 高速会话 AImageReader(%dx%d) 创建失败（%d），回退普通采集会话", (int)w,
			     (int)h, (int)hrst);
		}
	}

	const int32_t flo = plan.normal_lo, fhi = plan.normal_hi;
	const bool have_fps = fhi > 0;
	if (plan.normal_fps_fallback)
		blog(LOG_WARNING, "android-camera: 相机 '%s' 无法使用 %d-%d fps，回退为普通会话自动帧率", cam.id,
		     (int)c->fps_lo_pref, (int)c->fps_hi_pref);
	if (!have_fps)
		blog(LOG_WARNING, "android-camera: 相机 '%s' 未提供 AE 帧率列表，将使用设备默认帧率", cam.id);

	bool ok = true;
	ACameraDevice_StateCallbacks dev_cb = {NULL, on_device_disconnected, on_device_error, NULL};
	ACameraCaptureSession_stateCallbacks sess_cb = {
		NULL, on_session_closed, on_session_ready, on_session_active};

	ANativeWindow *target_window = NULL;

	if (want_gpu) {
		AImageReader *reader = NULL;
		ANativeWindow *win = NULL;
		int32_t fmt = AIMAGE_FORMAT_PRIVATE;
		media_status_t rst = AImageReader_newWithUsage(
			w, h, AIMAGE_FORMAT_PRIVATE, AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &reader);
		if (rst != AMEDIA_OK || !reader) {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通 AImageReader(PRIVATE %dx%d) 创建失败（%d），尝试 YUV_420_888(GPU)",
			     (int)w, (int)h, (int)rst);
			reader = NULL;
			fmt = AIMAGE_FORMAT_YUV_420_888;
			rst = AImageReader_newWithUsage(w, h, AIMAGE_FORMAT_YUV_420_888,
							AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES, &reader);
		}
		if (rst == AMEDIA_OK && reader) {
			if (AImageReader_getWindow(reader, &win) != AMEDIA_OK || !win) {
				blog(LOG_WARNING,
				     "android-camera: GPU 直通 AImageReader_getWindow 失败，回退 CPU 路径");
				AImageReader_delete(reader);
				reader = NULL;
				win = NULL;
			}
		} else {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通 AImageReader_newWithUsage(%dx%d) 失败（%d），回退 CPU 路径",
			     (int)w, (int)h, (int)rst);
			reader = NULL;
		}

		if (reader && win) {
			pthread_mutex_lock(&c->gpu_mx);
			s->gpu_reader = reader;
			s->gpu_window = win;
			s->gpu_mode = true;
			s->gpu_format = fmt;
			c->gpu_width = (uint32_t)w;
			c->gpu_height = (uint32_t)h;
			c->gpu_image = NULL;
			c->gpu_last_render_ns = os_gettime_ns();
			pthread_mutex_unlock(&c->gpu_mx);
			target_window = win;
		} else {
			os_atomic_set_long(&c->gpu_disabled, 1);
		}
	}

	if (!target_window) {
		const enum android_image_open_err ierr = android_image_source_open(
			&s->img, w, h, AIMAGE_FORMAT_YUV_420_888, MAX_IMAGES, "android-camera");
		if (ierr != ANDROID_IMAGE_OK) {
			if (ierr == ANDROID_IMAGE_ERR_BUSY) {
				set_error_key(c, "Err.CallbackBusy", NULL, 0);
			} else if (ierr == ANDROID_IMAGE_ERR_READER) {
				char wb[16], hb[16];
				snprintf(wb, sizeof(wb), "%d", (int) w);
				snprintf(hb, sizeof(hb), "%d", (int) h);
				const char *args[] = {wb, hb};
				set_error_key(c, "Err.ImageReader", args, 2);
			} else if (ierr == ANDROID_IMAGE_ERR_CTX) {
				set_error_key(c, "Err.CallbackAlloc", NULL, 0);
			} else if (ierr == ANDROID_IMAGE_ERR_LISTENER) {
				set_error_key(c, "Err.ImageListener", NULL, 0);
			} else {
				set_error_key(c, "Err.NoWindow", NULL, 0);
			}
			ok = false;
			goto fail;
		}
		target_window = s->img.window;
	}

	const camera_status_t ost = ACameraManager_openCamera(c->manager, cam.raw, &dev_cb, &s->device);
	if (ost != ACAMERA_OK || !s->device) {
		char sb[16];
		snprintf(sb, sizeof(sb), "%d", (int) ost);
		const char *args[] = {cam.id, camera_status_text(ost), sb};
		set_error_key(c, "Err.OpenCamera", args, 3);
		blog(LOG_ERROR, "android-camera: %s", c->last_error);
		ok = false;
		goto fail;
	}

	if (ACaptureSessionOutputContainer_create(&s->container) != ACAMERA_OK) {
		set_error_key(c, "Err.OutputContainer", NULL, 0);
		ok = false;
		goto fail;
	}
	if (ACaptureSessionOutput_create(target_window, &s->output) != ACAMERA_OK) {
		set_error_key(c, "Err.SessionOutput", NULL, 0);
		ok = false;
		goto fail;
	}
	if (ACaptureSessionOutputContainer_add(s->container, s->output) != ACAMERA_OK) {
		set_error_key(c, "Err.AddOutput", NULL, 0);
		ok = false;
		goto fail;
	}

	if (have_fps && caps.fps_is_session_key) {
		const int32_t init_pair[2] = {flo, fhi};
		if (ACameraDevice_createCaptureRequest(s->device, TEMPLATE_RECORD, &s->session_params) == ACAMERA_OK &&
		    s->session_params) {
			if (ACaptureRequest_setEntry_i32(s->session_params, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, init_pair) !=
			    ACAMERA_OK) {
				blog(LOG_WARNING, "android-camera: 设置会话参数帧率 %d-%d fps 失败，将回退到普通请求配置",
					 (int) flo, (int) fhi);
				ACaptureRequest_free(s->session_params);
				s->session_params = NULL;
			}
		} else {
			s->session_params = NULL;
			blog(LOG_WARNING, "android-camera: 创建会话参数请求失败，将回退到普通请求配置帧率");
		}
	}

	camera_status_t sst;
	if (s->session_params)
		sst = ACameraDevice_createCaptureSessionWithSessionParameters(s->device, s->container, s->session_params,
											&sess_cb, &s->session);
	else
		sst = ACameraDevice_createCaptureSession(s->device, s->container, &sess_cb, &s->session);
	if (sst != ACAMERA_OK || !s->session) {
		if (s->gpu_mode &&
		    (sst == ACAMERA_ERROR_STREAM_CONFIGURE_FAIL || sst == ACAMERA_ERROR_UNSUPPORTED_OPERATION ||
		     sst == ACAMERA_ERROR_INVALID_PARAMETER)) {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通会话配置失败（fmt=%s %dx%d，状态=%d %s），自动回退 CPU 路径",
			     gpu_format_name(s->gpu_format), (int)w, (int)h, (int)sst, camera_status_text(sst));
			os_atomic_set_long(&c->gpu_disabled, 1);
			close_capture_locked(c, "GPU流配置失败回退CPU");
			return open_capture_locked(c, false);
		}
		char sb[16], wb[16], hb[16], flb[16], fhb[16];
		snprintf(sb, sizeof(sb), "%d", (int) sst);
		snprintf(wb, sizeof(wb), "%d", (int) w);
		snprintf(hb, sizeof(hb), "%d", (int) h);
		snprintf(flb, sizeof(flb), "%d", (int) flo);
		snprintf(fhb, sizeof(fhb), "%d", (int) fhi);
		const char *args[] = {camera_status_text(sst), sb, wb, hb, flb, fhb};
		set_error_key(c, "Err.CreateSession", args, 6);
		ok = false;
		goto fail;
	}

	if (ACameraDevice_createCaptureRequest(s->device, TEMPLATE_RECORD, &s->request) != ACAMERA_OK || !s->request) {
		set_error_key(c, "Err.CreateRequest", NULL, 0);
		ok = false;
		goto fail;
	}
	if (ACameraOutputTarget_create(target_window, &s->target) != ACAMERA_OK || !s->target) {
		set_error_key(c, "Err.OutputTarget", NULL, 0);
		ok = false;
		goto fail;
	}
	if (ACaptureRequest_addTarget(s->request, s->target) != ACAMERA_OK) {
		set_error_key(c, "Err.AddTarget", NULL, 0);
		ok = false;
		goto fail;
	}

	if (have_fps) {
		const int32_t pair[2] = {flo, fhi};
		const camera_status_t fst =
			ACaptureRequest_setEntry_i32(s->request, ACAMERA_CONTROL_AE_TARGET_FPS_RANGE, 2, pair);
		if (fst != ACAMERA_OK)
			blog(LOG_WARNING, "android-camera: 设置重复请求帧率 %d-%d fps 失败：%s（将使用设备默认帧率）",
				 (int) flo, (int) fhi, camera_status_text(fst));
	}
	if (can_zoom) {
		const camera_status_t zst =
			ACaptureRequest_setEntry_float(s->request, ACAMERA_CONTROL_ZOOM_RATIO, 1, &eff_zoom);
		if (zst != ACAMERA_OK)
			blog(LOG_WARNING, "android-camera: 设置初始变焦 %.2fx 失败：%s", eff_zoom,
			     camera_status_text(zst));
	}

	ACaptureRequest *reqs[1] = {s->request};
	const camera_status_t rst = ACameraCaptureSession_setRepeatingRequest(s->session, NULL, 1, reqs, NULL);
	if (rst != ACAMERA_OK) {
		char sb[16];
		snprintf(sb, sizeof(sb), "%d", (int) rst);
		const char *args[] = {camera_status_text(rst), sb};
		set_error_key(c, "Err.RepeatingRequest", args, 2);
		ok = false;
		goto fail;
	}

	s->width = w;
	s->height = h;
	s->fps_lo = have_fps ? flo : 0;
	s->fps_hi = have_fps ? fhi : 0;
	s->auto_canvas_fps = auto_canvas_fps;
	snprintf(s->camera_id, sizeof(s->camera_id), "%s", cam.raw);
	s->zoom_min = cam.zoom_min;
	s->zoom_max = cam.zoom_max;
	s->zoom_applied = eff_zoom;
	c->frames_out = 0;
	c->frames_dropped = 0;
	os_atomic_set_long(&c->gpu_fallback_pending, 0);
	if (s->gpu_mode) {
		/* 清空旧 CPU 异步帧，避免 GPU 首帧到达前或切换瞬间混出旧画面。 */
		os_atomic_set_long(&c->cpu_width, 0);
		os_atomic_set_long(&c->cpu_height, 0);
		obs_source_output_video(c->source, NULL);
		os_atomic_set_long(&c->gpu_active, 1);
	} else {
		os_atomic_set_long(&c->gpu_active, 0);
	}
	arm_watchdog(c); // 首帧慢是常态（AE 起来、缓冲填满），基准必须跟着这次重开走

	/* 把"这次真的在用哪颗镜头"回写进源的 facing。理由：camera_id 允许留空走自动档，所以"当前是前置
	 * 还是后置"只有这里知道，而主界面那颗一键前后置（P-17-e）必须先知道现状才翻得对 —— 与其让前端
	 * 另存一份朝向、两边各说各话，不如把这份真相写回设置这一个地方。
	 * 只在真的不一样时才写：自动档解析出来的结果通常就等于 facing_pref，没必要每次开相机都脏一次存档。
	 * 收敛性：下一次 update 读到的 facing 就是这颗，camera_id 仍为空 ⇒ 按朝向挑，挑到同一颗。
	 * 直接改 obs_source_get_settings 拿到的那个对象（不是副本）有上游先例：win-dshow.cpp:1074 的
	 * DShowInput::SetActive 就是这么把 active 写回自己源的设置的。 */
	obs_data_t *live = obs_source_get_settings(c->source);
	if (live) {
		if (obs_data_get_int(live, "facing") != (long long)cam.facing)
			obs_data_set_int(live, "facing", cam.facing);
		obs_data_release(live);
	}

	/* "走没走会话参数"要能在日志里看出来：同一档帧率走两条路，撞上的症状（配不出会话、
	 * 起来头几帧掉帧）归因不一样，而属性页上这两条路看起来是完全一样的。 */
	char fps_text[64];
	if (!have_fps)
		snprintf(fps_text, sizeof(fps_text), "不下发（设备默认）");
	else
		snprintf(fps_text, sizeof(fps_text), "%d-%d（%s）", (int) flo, (int) fhi,
			 s->session_params ? "会话参数 + 重复请求" : "只重复请求");

	blog(LOG_INFO, "android-camera: 源 '%s' 开始采集 —— 路径=%s 相机='%s' %s 转角=%d° 尺寸=%dx%d 帧率=%s "
			       "格式=%s 缓冲 maxImages=%d 画面旋转=%d°",
	     obs_source_get_name(c->source), s->gpu_mode ? "GPU直通" : "CPU转换", cam.id, facing_name(cam.facing),
	     cam.orientation, (int) w, (int) h, fps_text,
	     s->gpu_mode ? gpu_format_name(s->gpu_format) : "YUV_420_888", MAX_IMAGES, c->rotation);

	/* 旋转项每帧读的一次落地：libobs 在渲染异步帧时按 source->async_rotation 转画面，
	 * GPU 路径则在 video_render 中按 rotation_atomic 做完全等价的矩阵变换。放最后、放在所有可能
	 * 失败的分支之后 —— 采集没起来就别改这个全局态，否则失败一次会把旧值也带歪。 */
	os_atomic_set_long(&c->rotation_atomic, c->rotation);
	obs_source_set_async_rotation(c->source, c->rotation);
	return true;

fail:
	close_capture_locked(c, "打开失败回退");
	return false;
}

/* 四个调用点（activate / deactivate / update / destroy）都走这两个外壳。
 * 锁的粒度就是"一次完整的开或拆"，不在锁里跑采集回调 —— 那条线程从来不拿这把锁。
 * android_camera_gpu_supported() 内部会调用 obs_enter_graphics()，因此在拿 c->mtx 之前先探测。 */
static bool open_capture(struct camera2_source *c)
{
	bool allow_gpu = false;
	if (should_use_gpu_passthrough(c)) {
		if (android_camera_gpu_supported())
			allow_gpu = true;
		else
			os_atomic_set_long(&c->gpu_disabled, 1);
	}
	pthread_mutex_lock(&c->mtx);
	const bool ok = open_capture_locked(c, allow_gpu);
	pthread_mutex_unlock(&c->mtx);
	return ok;
}

static void close_capture(struct camera2_source *c, const char *why)
{
	pthread_mutex_lock(&c->mtx);
	close_capture_locked(c, why);
	pthread_mutex_unlock(&c->mtx);
}

static uint32_t camera2_get_dim(struct camera2_source *c, bool height)
{
	uint32_t raw_w = 0, raw_h = 0;

	if (os_atomic_load_long(&c->gpu_active)) {
		pthread_mutex_lock(&c->gpu_mx);
		raw_w = c->gpu_tex_width ? c->gpu_tex_width : c->gpu_width;
		raw_h = c->gpu_tex_height ? c->gpu_tex_height : c->gpu_height;
		pthread_mutex_unlock(&c->gpu_mx);
	} else {
		raw_w = (uint32_t)os_atomic_load_long(&c->cpu_width);
		raw_h = (uint32_t)os_atomic_load_long(&c->cpu_height);
	}

	const long rot = os_atomic_load_long(&c->rotation_atomic);
	if ((rot % 180) != 0)
		return height ? raw_w : raw_h;
	return height ? raw_h : raw_w;
}

static uint32_t camera2_get_width(void *data)
{
	return camera2_get_dim(data, false);
}

static uint32_t camera2_get_height(void *data)
{
	return camera2_get_dim(data, true);
}

static void camera2_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct camera2_source *c = data;

	if (!os_atomic_load_long(&c->gpu_active)) {
		gs_android_external_texture_t *stale_ext = NULL;
		pthread_mutex_lock(&c->gpu_mx);
		if (c->gpu_external && (c->gpu_external_stale || !c->s.gpu_reader)) {
			stale_ext = c->gpu_external;
			c->gpu_external = NULL;
			c->gpu_image = NULL;
			c->gpu_tex_width = 0;
			c->gpu_tex_height = 0;
			c->gpu_external_stale = false;
		}
		pthread_mutex_unlock(&c->gpu_mx);
		if (stale_ext)
			gs_android_external_texture_destroy(stale_ext);

		obs_source_draw_async_frame(c->source);
		return;
	}

	const uint64_t now_ns = os_gettime_ns();
	bool gpu_failed = false;
	bool first_frame = false;
	bool log_milestone = false;
	uint64_t milestone_num = 0;
	int32_t log_iw = 0, log_ih = 0, log_fmt = 0;
	uint32_t log_vw = 0, log_vh = 0;
	AImageCropRect log_crop = {0};
	bool log_had_acq_fence = false;
	bool log_had_rel_fence = false;

	pthread_mutex_lock(&c->gpu_mx);
	c->gpu_last_render_ns = now_ns;

	if (c->gpu_external_stale && c->gpu_external) {
		gs_android_external_texture_destroy(c->gpu_external);
		c->gpu_external = NULL;
		c->gpu_image = NULL;
		c->gpu_tex_width = 0;
		c->gpu_tex_height = 0;
		c->gpu_external_stale = false;
	}

	AImageReader *reader = c->s.gpu_reader;
	AImage *new_img = NULL;
	int acquire_fence_fd = -1;
	if (reader) {
		const media_status_t acq = AImageReader_acquireLatestImageAsync(reader, &new_img, &acquire_fence_fd);
		if (acq != AMEDIA_OK || !new_img) {
			if (acquire_fence_fd >= 0) {
				close(acquire_fence_fd);
				acquire_fence_fd = -1;
			}
			new_img = NULL;
			if (acq != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
				blog(LOG_WARNING,
				     "android-camera: GPU 直通 acquireLatestImageAsync 失败（%d），回退 CPU 路径",
				     (int)acq);
				gpu_failed = true;
			}
		}
	}

	if (new_img) {
		AHardwareBuffer *hb = NULL;
		int32_t iw = 0, ih = 0;
		AImageCropRect crop = {0};
		bool meta_ok = AImage_getHardwareBuffer(new_img, &hb) == AMEDIA_OK && hb != NULL &&
			       AImage_getWidth(new_img, &iw) == AMEDIA_OK &&
			       AImage_getHeight(new_img, &ih) == AMEDIA_OK && iw > 0 && ih > 0;
		if (meta_ok) {
			if (AImage_getCropRect(new_img, &crop) != AMEDIA_OK || crop.right <= crop.left ||
			    crop.bottom <= crop.top || crop.left < 0 || crop.top < 0 || crop.right > iw ||
			    crop.bottom > ih) {
				crop.left = 0;
				crop.top = 0;
				crop.right = iw;
				crop.bottom = ih;
			}
			const uint32_t vis_w = (uint32_t)(crop.right - crop.left);
			const uint32_t vis_h = (uint32_t)(crop.bottom - crop.top);

			if (c->gpu_external && (c->gpu_tex_width != vis_w || c->gpu_tex_height != vis_h)) {
				gs_android_external_texture_t *replacement =
					gs_android_external_texture_create(vis_w, vis_h);
				if (replacement) {
					gs_android_external_texture_destroy(c->gpu_external);
					c->gpu_external = replacement;
					c->gpu_image = NULL;
					c->gpu_tex_width = vis_w;
					c->gpu_tex_height = vis_h;
				} else {
					blog(LOG_WARNING,
					     "android-camera: GPU 直通调整外部纹理尺寸(%ux%u)失败，回退 CPU 路径",
					     vis_w, vis_h);
					gpu_failed = true;
				}
			}

			if (!gpu_failed && !c->gpu_external) {
				c->gpu_external = gs_android_external_texture_create(vis_w, vis_h);
				c->gpu_tex_width = c->gpu_external ? vis_w : 0;
				c->gpu_tex_height = c->gpu_external ? vis_h : 0;
				if (!c->gpu_external) {
					blog(LOG_WARNING,
					     "android-camera: GPU 直通创建外部纹理(%ux%u)失败，回退 CPU 路径", vis_w,
					     vis_h);
					gpu_failed = true;
				}
			}

			if (!gpu_failed && c->gpu_external &&
			    gs_android_external_texture_set_buffer(c->gpu_external, hb)) {
				const float u0 = (float)crop.left / (float)iw;
				const float du = (float)vis_w / (float)iw;
				const float v0 = (float)crop.top / (float)ih;
				const float dv = (float)vis_h / (float)ih;
				const float matrix[16] = {
					du,   0.0f, 0.0f, 0.0f,
					0.0f, -dv,  0.0f, 0.0f,
					0.0f, 0.0f, 1.0f, 0.0f,
					u0,   v0 + dv, 0.0f, 1.0f,
				};
				const int in_fence = acquire_fence_fd;
				acquire_fence_fd = -1;
				int release_fence_fd = -1;
				gs_texture_t *rendered = gs_android_external_texture_render_fenced(
					c->gpu_external, matrix, in_fence, &release_fence_fd);
				if (rendered) {
					c->gpu_image = rendered;
					os_atomic_set_long(&c->gpu_received_frame, 1);
					c->frames_out++;
					os_atomic_inc_long(&c->frame_seq);
					if (c->frames_out == 1)
						first_frame = true;
					if (c->frames_out == 1 || (c->frames_out % 300) == 0) {
						log_milestone = true;
						milestone_num = c->frames_out;
						log_iw = iw;
						log_ih = ih;
						log_vw = vis_w;
						log_vh = vis_h;
						log_crop = crop;
						log_fmt = c->s.gpu_format;
						log_had_acq_fence = in_fence >= 0;
						log_had_rel_fence = release_fence_fd >= 0;
					}
				} else {
					blog(LOG_WARNING,
					     "android-camera: GPU 直通 OES->2D 渲染失败（buf=%dx%d vis=%ux%u had_fence=%s），回退 CPU 路径",
					     iw, ih, vis_w, vis_h, in_fence >= 0 ? "yes" : "no");
					gpu_failed = true;
				}
				AImage_deleteAsync(new_img, release_fence_fd);
				new_img = NULL;
			} else if (!gpu_failed) {
				blog(LOG_WARNING,
				     "android-camera: GPU 直通导入 AHardwareBuffer 失败（buf=%dx%d vis=%ux%u），回退 CPU 路径",
				     iw, ih, vis_w, vis_h);
				gpu_failed = true;
			}
		} else {
			blog(LOG_WARNING,
			     "android-camera: GPU 直通读取 AImage/AHardwareBuffer 失败（iw=%d ih=%d hb=%p），回退 CPU 路径",
			     iw, ih, (void *)hb);
			gpu_failed = true;
		}

		if (new_img) {
			AImage_deleteAsync(new_img, acquire_fence_fd);
			acquire_fence_fd = -1;
		}
	}

	if (gpu_failed) {
		os_atomic_set_long(&c->gpu_disabled, 1);
		os_atomic_set_long(&c->gpu_active, 0);
		os_atomic_set_long(&c->gpu_fallback_pending, 1);
	}

	gs_texture_t *tex = c->gpu_image;
	const uint32_t draw_w = c->gpu_tex_width;
	const uint32_t draw_h = c->gpu_tex_height;
	pthread_mutex_unlock(&c->gpu_mx);

	if (first_frame)
		obs_source_update_properties(c->source);

	const long rot = os_atomic_load_long(&c->rotation_atomic);
	if (log_milestone) {
		blog(LOG_INFO,
		     "android-camera: 第 %llu 帧（GPU直通，输出=%ux%u，原始=%dx%d，裁剪=(%d,%d,%d,%d)，格式=%s，acquire_fence=%s，release_fence=%s，画面旋转=%ld°）",
		     (unsigned long long)milestone_num, draw_w ? draw_w : log_vw, draw_h ? draw_h : log_vh, log_iw,
		     log_ih, log_crop.left, log_crop.top, log_crop.right, log_crop.bottom, gpu_format_name(log_fmt),
		     log_had_acq_fence ? "yes" : "no", log_had_rel_fence ? "yes" : "no", rot);
	}

	if (tex && draw_w && draw_h) {
		const bool prev_linear = gs_set_linear_srgb(false);
		if (rot) {
			float tx = 0.0f, ty = 0.0f;
			switch (rot) {
			case 90:
				ty = (float)draw_w;
				break;
			case 270:
				tx = (float)draw_h;
				break;
			case 180:
				tx = (float)draw_w;
				ty = (float)draw_h;
				break;
			}
			gs_matrix_push();
			gs_matrix_translate3f(tx, ty, 0.0f);
			gs_matrix_rotaa4f(0.0f, 0.0f, -1.0f, RAD((float)rot));
		}
		gs_effect_t *draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
		while (gs_effect_loop(draw, "Draw"))
			obs_source_draw(tex, 0, 0, draw_w, draw_h, false);
		if (rot)
			gs_matrix_pop();
		gs_set_linear_srgb(prev_linear);
	}
}

/* ---------------------------- f 腿：生命周期 ---------------------------- */
/* 三条规矩，都是量出来的：
 *   1) **"此刻该不该占着相机"不由本文件判断**。答案在相机总线那格 capture_allowed 里，
 *      写它的是前端的 Qt applicationStateChanged（libobs/obs-android.h 的 P-17 段 +
 *      frontend/widgets/OBSAndroidPermissions.cpp）。本文件只按答案开/拆，不自己记一份
 *      "现在是前台还是后台"—— 与 e 腿那颗前后置按钮同一个形状：真相一份，别处声明。
 *      为什么必须交还：Activity 停到后台后窗口没了而设备还占着，下次进应用就是
 *      ACAMERA_ERROR_CAMERA_IN_USE。
 *   2) **这一段和 activate/deactivate/update 在同一根线程上**：obs_source_video_tick 里
 *      "activate_refs 跳变就调 activate/deactivate"（obs-source.c:1440-1461）与末尾那句
 *      video_tick 是一次调用的前后脚，而它整体跑在 obs-video.c 的视频线程上。
 *      ⇒ 从这里开/拆不引入新的锁序，也不会和 update() 抢；与 c 腿那两条相机框架线程的
 *      区别正在这里（那两条不许碰源，见上面的回调注释）。
 *   3) **重开只在源 active 时做**。obs-video.c:66-71 那个循环把 tick 发给**所有**源，
 *      不看 active 也不看 showing，所以这一条得自己判 —— 漏了就会长出"没在预览里却占着相机"
 *      这种谁也看不见的占用，而 camera2_update 里躲的正是同一种状态。 */
static void camera2_video_tick(void *data, float seconds)
{
	struct camera2_source *c = data;
	const uint64_t now = os_gettime_ns();
	const bool allowed = obs_android_camera_capture_allowed();

	UNUSED_PARAMETER(seconds);

	/* 1) 交还：HOME / 切应用 / 锁屏。没开着的时候 close_capture 自己空转，所以不必先判 open。 */
	if (!allowed && capture_is_open(c)) {
		close_capture(c, "面已离开");
		set_error_key(c, "Err.Backgrounded", NULL, 0);
		return;
	}

	/* 1.5) GPU 运行时回退、高速会话异步失败回退、画布帧率变化动态重协商、去隔行/异步滤镜兼容与隐藏源排空。 */
	if (capture_is_open(c)) {
		if (c->s.high_speed_id > 0 && obs_android_camera_high_speed_failed(c->s.high_speed_id)) {
			blog(LOG_WARNING, "android-camera: 源 '%s' 高速会话#%lld 异步失败，自动回退普通采集会话",
			     obs_source_get_name(c->source), (long long)c->s.high_speed_id);
			os_atomic_set_long(&c->high_speed_disabled, 1);
			close_capture(c, "高速会话异步失败回退");
		} else if (c->fps_lo_pref == 0 && c->fps_hi_pref == 0 && c->last_canvas_fps > 0) {
			const int32_t cur_canvas_fps = obs_canvas_target_fps();
			if (cur_canvas_fps != c->last_canvas_fps) {
				blog(LOG_INFO,
				     "android-camera: 源 '%s' 检测到 OBS 画布帧率变化（%d -> %d fps），动态重协商自动帧率",
				     obs_source_get_name(c->source), (int)c->last_canvas_fps, (int)cur_canvas_fps);
				c->last_canvas_fps = cur_canvas_fps;
				os_atomic_set_long(&c->high_speed_disabled, 0);
				close_capture(c, "画布帧率变化重协商");
			}
		}
	}
	if (capture_is_open(c)) {
		if (os_atomic_load_long(&c->gpu_fallback_pending)) {
			os_atomic_set_long(&c->gpu_fallback_pending, 0);
			close_capture(c, "GPU直通回退CPU");
		} else if (os_atomic_load_long(&c->gpu_active) && has_deinterlacing(c->source)) {
			blog(LOG_INFO, "android-camera: 源 '%s' 已启用去隔行，自动切换为 CPU 转换路径",
			     obs_source_get_name(c->source));
			close_capture(c, "去隔行回退CPU");
		} else if (os_atomic_load_long(&c->gpu_active) && has_active_async_video_filter(c->source)) {
			blog(LOG_INFO, "android-camera: 源 '%s' 检测到异步视频滤镜，自动切换为 CPU 转换路径",
			     obs_source_get_name(c->source));
			close_capture(c, "异步滤镜回退CPU");
		} else if (!os_atomic_load_long(&c->gpu_active) && should_use_gpu_passthrough(c)) {
			blog(LOG_INFO, "android-camera: 源 '%s' 已满足 GPU 直通条件，自动切回 GPU 直通路径",
			     obs_source_get_name(c->source));
			close_capture(c, "恢复GPU直通");
		} else if (os_atomic_load_long(&c->gpu_active)) {
			bool drain_failed = false;
			pthread_mutex_lock(&c->gpu_mx);
			if (c->s.gpu_reader && c->gpu_last_render_ns > 0 && now > c->gpu_last_render_ns &&
			    now - c->gpu_last_render_ns > GPU_HIDDEN_DRAIN_NS) {
				AImage *img = NULL;
				int acq_fence = -1;
				const media_status_t acq =
					AImageReader_acquireLatestImageAsync(c->s.gpu_reader, &img, &acq_fence);
				if (acq == AMEDIA_OK && img) {
					AImage_deleteAsync(img, acq_fence);
					os_atomic_inc_long(&c->frame_seq);
				} else {
					if (acq_fence >= 0)
						close(acq_fence);
					if (acq != AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE) {
						blog(LOG_WARNING,
						     "android-camera: GPU 直通后台排空失败（%d），回退 CPU 路径",
						     (int)acq);
						drain_failed = true;
					}
				}
			}
			pthread_mutex_unlock(&c->gpu_mx);
			if (drain_failed) {
				os_atomic_set_long(&c->gpu_disabled, 1);
				os_atomic_set_long(&c->gpu_active, 0);
				close_capture(c, "GPU排空失败回退CPU");
			}
		}
	}

	/* 2) 认活：这一拍比上一拍多出了帧，就把基准、退避、失联计数一起清零。 */
	const long seq = os_atomic_load_long(&c->frame_seq);
	if (seq != c->last_seq) {
		c->last_seq = seq;
		c->last_alive_ns = now;
		c->stall_count = 0;
		c->retry_ms = 0;
		c->next_retry_ns = 0;
	}

	/* 3) 失联：开着却连续 FRAME_STALL_NS 不出帧就拆掉，重开交给下面第 4 支（这一拍就走到它）。
	 *    这是 onDisconnected/onError 唯一的出口 —— 那两个回调不许碰源，只能由这里量。
	 *    限量：连着失联只报前三次，之后一句收尾，免得真坏了就把日志刷满。 */
	if (capture_is_open(c) && now - c->last_alive_ns > FRAME_STALL_NS) {
		const unsigned silent_ms = (unsigned)((now - c->last_alive_ns) / 1000000ULL);
		if (c->s.high_speed_id > 0 && c->frames_out == 0) {
			blog(LOG_WARNING,
			     "android-camera: 源 '%s' 高速会话#%lld 启动 %u ms 无首帧，取消高速会话并回退普通采集",
			     obs_source_get_name(c->source), (long long)c->s.high_speed_id, silent_ms);
			os_atomic_set_long(&c->high_speed_disabled, 1);
			close_capture(c, "高速会话超时回退");
		} else {
			if (c->stall_count < 3)
				blog(LOG_WARNING, "android-camera: 源 '%s' 已 %u ms 未收到新帧（第 %u 次），正在重启采集",
				     obs_source_get_name(c->source), silent_ms, c->stall_count + 1);
			else if (c->stall_count == 3)
				blog(LOG_WARNING, "android-camera: 源 '%s' 持续超时无新帧，后续将抑制重复告警",
				     obs_source_get_name(c->source));
			c->stall_count++;
			close_capture(c, "失联");
			char ms_buf[16];
			snprintf(ms_buf, sizeof(ms_buf), "%u", silent_ms);
			const char *args[] = {ms_buf};
			set_error_key(c, "Err.Stalled", args, 1);
		}
		/* 不回 return：接着让第 4 支试一次重开。arm_watchdog 在开成功时才挂，
		 * 所以这里不会当场又判一次失联（那时 capture_is_open 已经是 false）。 */
	}

	/* 4) 重开：该采、没开、源在预览里、且退避到期。 */
	if (allowed && !capture_is_open(c) && obs_source_active(c->source) && now >= c->next_retry_ns) {
		if (open_capture(c)) {
			c->retry_ms = 0;
			c->next_retry_ns = 0;
		} else {
			c->retry_ms = c->retry_ms ? (c->retry_ms * 2ULL > RETRY_BACKOFF_MAX_MS ? RETRY_BACKOFF_MAX_MS
											       : c->retry_ms * 2ULL)
						  : RETRY_BACKOFF_MIN_MS;
			c->next_retry_ns = now + c->retry_ms * 1000000ULL;
			blog(LOG_INFO, "android-camera: 源 '%s' 启动采集失败（%s），%llu ms 后重试",
			     obs_source_get_name(c->source), c->last_error[0] ? c->last_error : "(未知原因)",
			     (unsigned long long) c->retry_ms);
		}
	}
}

/* ------------------------------- 源接口 ------------------------------- */

static const char *camera2_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("AndroidCamera");
}

static void camera2_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "camera_id", "");
	obs_data_set_default_int(settings, "facing", -1);
	obs_data_set_default_bool(settings, "gpu_passthrough", true);
	obs_data_set_default_int(settings, "colorspace", VIDEO_CS_DEFAULT);
	obs_data_set_default_int(settings, "color_range", VIDEO_RANGE_DEFAULT);
	/* d 腿：这两把都是**串**而不是拆成四个 int —— 属性下拉是一把 key 对一个控件，而串本身人眼可读
	 * （"1280x720" / "10-30"）。空串 = 自动。 */
	obs_data_set_default_string(settings, "cap_size", "");
	obs_data_set_default_string(settings, "fps", "");
	obs_data_set_default_int(settings, "rotation", 0);
	obs_data_set_default_double(settings, "zoom_ratio", 1.0);
}

static void camera2_load_settings(struct camera2_source *data, obs_data_t *settings)
{
	scrub_id(data->camera_id, sizeof(data->camera_id), obs_data_get_string(settings, "camera_id"));

	const long long f = obs_data_get_int(settings, "facing");
	data->facing_pref = (f == ACAMERA_LENS_FACING_FRONT || f == ACAMERA_LENS_FACING_BACK) ? (int) f : -1;

	os_atomic_set_long(&data->gpu_passthrough_pref, obs_data_get_bool(settings, "gpu_passthrough") ? 1 : 0);

	const long long cs = obs_data_get_int(settings, "colorspace");
	os_atomic_set_long(&data->color_space_pref, cs == VIDEO_CS_601 || cs == VIDEO_CS_709 ? (long)cs : VIDEO_CS_DEFAULT);
	const long long range = obs_data_get_int(settings, "color_range");
	os_atomic_set_long(&data->color_range_pref,
			   range == VIDEO_RANGE_PARTIAL || range == VIDEO_RANGE_FULL ? (long)range : VIDEO_RANGE_DEFAULT);

	/* 分辨率/帧率两档同样是被手改过的磁盘输入：解析不出来（空串 = 自动、写了"auto"、只写了一个数）
	 * 一律归 0/0 = 自动档，而不是报错。至于"这一档这台相机到底有没有"，那是 resolve_* 拿着设备表
	 * 去校验的事 —— 走到这里都还没定这次要开哪台。 */
	int cw = 0, ch = 0;
	if (sscanf(obs_data_get_string(settings, "cap_size"), "%dx%d", &cw, &ch) != 2 || cw <= 0 || ch <= 0)
		cw = ch = 0;
	data->cap_w_pref = cw;
	data->cap_h_pref = ch;

	int flo = 0, fhi = 0;
	if (sscanf(obs_data_get_string(settings, "fps"), "%d-%d", &flo, &fhi) != 2 || flo <= 0 || fhi <= 0 || flo > fhi)
		flo = fhi = 0;
	data->fps_lo_pref = flo;
	data->fps_hi_pref = fhi;

	/* 旋转同样是可手改的磁盘输入：只认 0/90/180/270 四个值，别的（负角、非 90 倍数）归 0。
	 * libobs 的 rotate_async_video 只实现了这四档的平移补偿，喂别的角度会得到错位画面。 */
	const long long rot = obs_data_get_int(settings, "rotation");
	data->rotation = (rot == 90 || rot == 180 || rot == 270) ? (int) rot : 0;
	os_atomic_set_long(&data->rotation_atomic, data->rotation);

	const double zr = obs_data_get_double(settings, "zoom_ratio");
	data->zoom_ratio_pref = (zr > 0.05 && zr < 100.0) ? (float)zr : 1.0f;
}

static void *camera2_create(obs_data_t *settings, obs_source_t *source)
{
	pthread_once(&image_dataspace_once, load_image_dataspace);
	struct camera2_source *data = bzalloc(sizeof(*data));
	data->source = source;
	data->facing_pref = -1;
	/* 不用 PTHREAD_MUTEX_INITIALIZER 赋初值：那是 windows 的 pthread 移植层
	 * 过不了初始化器（threading.h 就是为这件事提供 init_value 的）。 */
	pthread_mutex_init_value(&data->mtx);
	if (pthread_mutex_init(&data->mtx, NULL) != 0)
		blog(LOG_ERROR, "android-camera: 初始化互斥锁失败，采集状态同步将受影响");
	pthread_mutex_init_value(&data->gpu_mx);
	if (pthread_mutex_init(&data->gpu_mx, NULL) != 0)
		blog(LOG_ERROR, "android-camera: 初始化 GPU 互斥锁失败");
	camera2_load_settings(data, settings);

	android_image_source_init(&data->s.img, source, data, camera2_on_frame, camera2_on_acquire_error);

	data->manager = ACameraManager_create();
	if (!data->manager) {
		blog(LOG_ERROR, "android-camera: ACameraManager_create() 失败（设备可能不支持 Camera2 API）");
		return data;
	}

	/* 建源就数一遍：b 腿的全部产品行为就是"数得出、报得清"，属性页也拿这份清单。 */
	struct camera2_info cams[MAX_CAMERAS];
	const int n = enum_cameras(data->manager, cams, MAX_CAMERAS);
	blog(LOG_INFO, "android-camera: 源 '%s' 已创建，检测到 %d 台相机", obs_source_get_name(source), n);

	log_camera_bus_state("建源");
	return data;
}

static void camera2_destroy(void *data)
{
	struct camera2_source *c = data;
	if (!c)
		return;
	/* 顺序是有讲究的：设备是从 manager 上开的，所以先把采集拆干净（session → device → reader），
	 * 再释放 GPU 外部纹理（必须在 graphics 上下文中），最后关 manager。
	 * deactivate 正常走完时这里是空转（close_capture 见什么都没建就直接返回）。 */
	close_capture(c, "destroy");

	obs_enter_graphics();
	pthread_mutex_lock(&c->gpu_mx);
	gs_android_external_texture_t *ext = c->gpu_external;
	c->gpu_external = NULL;
	c->gpu_image = NULL;
	c->gpu_tex_width = 0;
	c->gpu_tex_height = 0;
	c->gpu_external_stale = false;
	pthread_mutex_unlock(&c->gpu_mx);
	if (ext)
		gs_android_external_texture_destroy(ext);
	obs_leave_graphics();

	if (!android_image_source_destroy(&c->s.img)) {
		/* 那条 reader 回调线程仍握着 owner=c ⇒ data、锁、manager 一样都不能放。
		 * 这是故意泄漏：比随机崩在一个已被复用的堆块上便宜得多。 */
		blog(LOG_ERROR, "android-camera: 源 '%s' 的回调线程仍在场 —— 这次不释放 data/锁/manager（故意泄漏）",
		     obs_source_get_name(c->source));
		return;
	}
	if (c->manager)
		ACameraManager_delete(c->manager);
	pthread_mutex_destroy(&c->gpu_mx);
	pthread_mutex_destroy(&c->mtx);
	bfree(c->chroma);
	bfree(c);
}

static void camera2_activate(void *data)
{
	struct camera2_source *c = data;
	blog(LOG_INFO, "android-camera: 源 '%s' 已激活，目标相机='%s'（朝向偏好=%d）",
	     obs_source_get_name(c->source), c->camera_id[0] ? c->camera_id : "(未指定)", c->facing_pref);
	log_camera_bus_state("activate");

	if (!open_capture(c))
		blog(LOG_ERROR, "android-camera: 源 '%s' 激活后启动采集失败：%s", obs_source_get_name(c->source),
		     c->last_error[0] ? c->last_error : "(未知原因)");
}

static void camera2_deactivate(void *data)
{
	struct camera2_source *c = data;
	blog(LOG_INFO, "android-camera: 源 '%s' 已停用", obs_source_get_name(c->source));
	close_capture(c, "deactivate");
}

static void apply_live_zoom(struct camera2_source *c)
{
	pthread_mutex_lock(&c->mtx);
	struct camera2_stream *s = &c->s;
	const bool can_zoom = s->zoom_max > s->zoom_min + 0.01f;
	if (can_zoom) {
		const float z = clamp_zoom_ratio(c->zoom_ratio_pref, s->zoom_min, s->zoom_max);
		if (fabsf(z - s->zoom_applied) > 0.001f) {
			if (s->high_speed_id > 0) {
				obs_android_camera_set_high_speed_zoom(s->high_speed_id, z);
				s->zoom_applied = z;
				blog(LOG_INFO, "android-camera: 源 '%s' 高速会话#%lld 实时变焦 -> %.2fx",
				     obs_source_get_name(c->source), (long long)s->high_speed_id, z);
			} else if (s->session && s->request) {
				const camera_status_t zst =
					ACaptureRequest_setEntry_float(s->request, ACAMERA_CONTROL_ZOOM_RATIO, 1, &z);
				if (zst == ACAMERA_OK) {
					ACaptureRequest *reqs[1] = {s->request};
					const camera_status_t rst = ACameraCaptureSession_setRepeatingRequest(
						s->session, NULL, 1, reqs, NULL);
					if (rst == ACAMERA_OK) {
						s->zoom_applied = z;
						blog(LOG_INFO, "android-camera: 源 '%s' 实时变焦 -> %.2fx",
						     obs_source_get_name(c->source), z);
					} else {
						blog(LOG_WARNING, "android-camera: 更新变焦重复请求失败：%s",
						     camera_status_text(rst));
					}
				} else {
					blog(LOG_WARNING, "android-camera: 设置变焦 %.2fx 失败：%s", z,
					     camera_status_text(zst));
				}
			}
		}
	}
	pthread_mutex_unlock(&c->mtx);
}

static void camera2_update(void *data, obs_data_t *settings)
{
	struct camera2_source *c = data;
	char old_id[CAMERA_ID_LEN];
	const int old_facing = c->facing_pref;
	const int32_t old_w = c->cap_w_pref, old_h = c->cap_h_pref;
	const int32_t old_flo = c->fps_lo_pref, old_fhi = c->fps_hi_pref;
	const int old_rotation = c->rotation;
	const float old_zoom = c->zoom_ratio_pref;
	const bool was_gpu = os_atomic_load_long(&c->gpu_active) != 0;

	memcpy(old_id, c->camera_id, sizeof(old_id));
	camera2_load_settings(c, settings);

	/* 旋转不重建会话：CPU 路径由 libobs 每帧读 source->async_rotation，
	 * GPU 路径由 video_render 每帧读 rotation_atomic，改这里当场生效。 */
	if (old_rotation != c->rotation)
		obs_source_set_async_rotation(c->source, c->rotation);

	const bool id_changed = strcmp(old_id, c->camera_id) != 0;
	const bool facing_changed = old_facing != c->facing_pref;
	const bool size_changed = old_w != c->cap_w_pref || old_h != c->cap_h_pref;
	const bool fps_changed = old_flo != c->fps_lo_pref || old_fhi != c->fps_hi_pref;
	const bool zoom_changed = fabsf(old_zoom - c->zoom_ratio_pref) > 0.001f;

	if (id_changed || facing_changed || size_changed)
		os_atomic_set_long(&c->gpu_disabled, 0);
	if (id_changed || facing_changed || size_changed || fps_changed)
		os_atomic_set_long(&c->high_speed_disabled, 0);

	const bool want_gpu = should_use_gpu_passthrough(c);
	const bool mode_changed = capture_is_open(c) && (want_gpu != was_gpu);

	if (!id_changed && !facing_changed && !size_changed && !fps_changed && !mode_changed) {
		if (zoom_changed && capture_is_open(c))
			apply_live_zoom(c);
		return; // 旋转、变焦以及 CPU 路径下的色彩偏好调整不重建会话
	}

	/* 换相机要换那台独占设备，换尺寸要重配流（reader 和 session 都是按尺寸建的），换帧率虽然在
	 * 重复请求里就能改、但**会话参数**只有重开会话才谈得上，切换 GPU 直通/CPU 路径也需要重配
	 * AImageReader —— 并成一条"拆了重开"，日志里那句变了什么写全，别只报相机名。 */
	blog(LOG_INFO,
	     "android-camera: 采集配置已变更：相机 '%s'->'%s'，朝向 %d->%d，分辨率 %dx%d->%dx%d，帧率 %d-%d->%d-%d，"
	     "GPU直通 %s->%s（0/空 = 自动）",
	     old_id, c->camera_id, old_facing, c->facing_pref, (int) old_w, (int) old_h, (int) c->cap_w_pref,
	     (int) c->cap_h_pref, (int) old_flo, (int) old_fhi, (int) c->fps_lo_pref, (int) c->fps_hi_pref,
	     was_gpu ? "开" : "关", want_gpu ? "开" : "关");

	/* 换相机 = 换独占设备，只能拆了重开；正在采集才要重开，没 activate 的时候留着不动，
	 * 让 activate 那条路径去开（否则会出现"没在预览里却占着相机"这种谁也看不见的占用）。 */
	if (obs_source_active(c->source)) {
		close_capture(c, "update");
		if (!open_capture(c))
			blog(LOG_ERROR, "android-camera: 源 '%s' 更新配置后重启采集失败：%s",
			     obs_source_get_name(c->source), c->last_error[0] ? c->last_error : "(未知原因)");
	}
}

/* 属性页上的【申请相机权限】。用 add_button2 而不是 add_button —— 后者在
 * obs-properties.h:217 已标 OBS_DEPRECATED。priv 传的是 data，而属性页可能在建源之前打开
 * （那时 data 为 NULL），所以这里要判空。
 * 总线契约里 request_permission "不得阻塞等用户点框"，所以本函数返回时权限还没定；
 * 返回 false（不刷属性页）是故意的 —— 立刻刷新只会再显示一次"未授予"，反而像是按钮没反应。 */
static bool on_request_permission(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct camera2_source *c = data;

	const int r = obs_android_camera_request_permission();
	const char *what = r == 0 ? obs_module_text("Perm.AlreadyGranted")
				  : r == 1 ? obs_module_text("Perm.Requested")
					   : obs_module_text("Perm.Failed");
	blog(LOG_INFO, "android-camera: 属性页点【申请相机权限】，总线返回 %d —— %s", r, what);
	if (c) {
		const char *args[] = {what};
		set_error_key(c, "Err.PermPrefix", args, 1);
	}
	return false;
}

static void populate_camera_cap_props(obs_properties_t *props, struct camera2_source *c, ACameraManager *manager,
				      const char *camera_id, int facing_pref, int32_t want_w, int32_t want_h,
				      bool gpu_enabled, long color_space, long color_range)
{
	obs_property_t *sizes = obs_properties_get(props, "cap_size");
	obs_property_t *fpsl = obs_properties_get(props, "fps");
	obs_property_t *zoom = obs_properties_get(props, "zoom_ratio");
	if (!sizes || !fpsl)
		return;

	obs_property_list_clear(sizes);
	obs_property_list_clear(fpsl);

	struct camera2_caps caps;
	struct camera2_info sel;
	bool have_sel = false;
	bool have_caps = false;
	if (choose_camera(manager, camera_id, facing_pref, &sel, NULL)) {
		have_sel = true;
		have_caps = read_camera_caps(manager, &sel, &caps);
	}
	const bool can_high_speed = can_use_gpu_passthrough(c, gpu_enabled, color_space, color_range) &&
				    obs_android_camera_high_speed_ready();
	const int32_t canvas_fps = obs_canvas_target_fps();
	bool high_speed_failed = false;
	int32_t live_w = 0, live_h = 0, live_lo = 0, live_hi = 0;
	if (have_sel && c && pthread_mutex_trylock(&c->mtx) == 0) {
		const bool same_camera = strcmp(c->s.camera_id, sel.raw) == 0;
		high_speed_failed = same_camera && os_atomic_load_long(&c->high_speed_disabled) != 0;
		if (same_camera && (c->s.session || (c->s.high_speed_id > 0 && os_atomic_load_long(&c->gpu_received_frame))) &&
		    c->s.auto_canvas_fps == canvas_fps && (os_atomic_load_long(&c->gpu_passthrough_pref) != 0) == gpu_enabled &&
		    os_atomic_load_long(&c->color_space_pref) == color_space &&
		    os_atomic_load_long(&c->color_range_pref) == color_range) {
			live_w = c->s.width;
			live_h = c->s.height;
			live_lo = c->s.fps_lo;
			live_hi = c->s.fps_hi;
		}
		pthread_mutex_unlock(&c->mtx);
	}
	const struct camera2_capture_plan plan = have_caps ? resolve_capture_plan(&caps, want_w, want_h, 0, 0,
									      canvas_fps, can_high_speed && !high_speed_failed)
							 : (struct camera2_capture_plan){0};

	if (zoom) {
		const bool can_zoom = have_sel && sel.zoom_max > sel.zoom_min + 0.01f;
		if (can_zoom)
			obs_property_float_set_limits(zoom, (double)sel.zoom_min, (double)sel.zoom_max, 0.05);
		obs_property_set_visible(zoom, can_zoom);
	}

	char auto_size[128];
	{
		if (plan.auto_w > 0 && plan.auto_h > 0) {
			char aw[16], ah[16];
			snprintf(aw, sizeof(aw), "%d", (int)plan.auto_w);
			snprintf(ah, sizeof(ah), "%d", (int)plan.auto_h);
			const char *args[] = {aw, ah};
			format_locale_args(auto_size, sizeof(auto_size), "Resolution.AutoResolved", args, 2);
		} else {
			char mw[16], mh[16];
			snprintf(mw, sizeof(mw), "%d", CAP_MAX_WIDTH);
			snprintf(mh, sizeof(mh), "%d", CAP_MAX_HEIGHT);
			const char *args[] = {mw, mh};
			format_locale_args(auto_size, sizeof(auto_size), "Resolution.AutoMax", args, 2);
		}
	}

	if (have_caps && caps.num_sizes > 0) {
		obs_property_list_add_string(sizes, auto_size, "");
		for (int i = 0; i < caps.num_sizes; i++) {
			char label[128];
			char val[32];
			char mp[16];
			snprintf(val, sizeof(val), "%dx%d", (int)caps.w[i], (int)caps.h[i]);
			snprintf(mp, sizeof(mp), "%.1f", (double)caps.w[i] * (double)caps.h[i] / 1000000.0);
			const char *args[] = {val, mp};
			format_locale_args(label, sizeof(label), "Resolution.ItemFormat", args, 2);
			obs_property_list_add_string(sizes, label, val);
		}
	} else {
		obs_property_list_add_string(sizes, obs_module_text("Resolution.AutoNoTable"), "");
	}

	if (have_caps && (caps.num_fps > 0 || caps.num_hs > 0)) {
		char auto_fps[128];
		const bool live_match = live_w > 0 && live_w == plan.width && live_h == plan.height;
		const int32_t auto_lo = live_match ? live_lo : (plan.high_hi > 0 ? plan.high_lo : plan.normal_lo);
		const int32_t auto_hi = live_match ? live_hi : (plan.high_hi > 0 ? plan.high_hi : plan.normal_hi);
		if (auto_lo > 0 && auto_hi > 0) {
			char fps_range[32];
			snprintf(fps_range, sizeof(fps_range), "%d-%d", (int)auto_lo, (int)auto_hi);
			const char *args[] = {fps_range};
			format_locale_args(auto_fps, sizeof(auto_fps),
					   live_match ? "FrameRate.AutoResolved" : "FrameRate.AutoPlanned", args, 1);
			obs_property_list_add_string(fpsl, auto_fps, "");
		} else {
			obs_property_list_add_string(fpsl, obs_module_text("FrameRate.AutoMax"), "");
		}
		for (int i = 0; i < caps.num_fps; i++) {
			char label[128];
			char val[24];
			snprintf(val, sizeof(val), "%d-%d", (int)caps.fps_lo[i], (int)caps.fps_hi[i]);
			const char *args[] = {val};
			format_locale_args(label, sizeof(label),
					   (caps.fps_lo[i] == caps.fps_hi[i]) ? "FrameRate.Fixed" : "FrameRate.Range",
					   args, 1);
			obs_property_list_add_string(fpsl, label, val);
		}
		if (can_high_speed) {
			for (int i = 0; i < caps.num_hs; i++) {
				if (caps.hs[i].w != plan.width || caps.hs[i].h != plan.height)
					continue;
				if (caps_has_fps(&caps, caps.hs[i].fps_lo, caps.hs[i].fps_hi))
					continue;
				char label[128];
				char val[24];
				snprintf(val, sizeof(val), "%d-%d", (int)caps.hs[i].fps_lo, (int)caps.hs[i].fps_hi);
				const char *args[] = {val};
				format_locale_args(label, sizeof(label),
						   (caps.hs[i].fps_lo == caps.hs[i].fps_hi)
							   ? "FrameRate.HighSpeedFixed"
							   : "FrameRate.HighSpeedRange",
						   args, 1);
				obs_property_list_add_string(fpsl, label, val);
			}
		}
	} else {
		obs_property_list_add_string(fpsl, obs_module_text("FrameRate.AutoNoTable"), "");
	}
}

static bool on_camera_prop_modified(void *priv, obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	struct camera2_source *c = priv;
	ACameraManager *manager = c ? c->manager : ACameraManager_create();
	const bool own_manager = c ? false : true;

	char cam_id[CAMERA_ID_LEN];
	scrub_id(cam_id, sizeof(cam_id), obs_data_get_string(settings, "camera_id"));
	const long long f = obs_data_get_int(settings, "facing");
	const int facing_pref = (f == ACAMERA_LENS_FACING_FRONT || f == ACAMERA_LENS_FACING_BACK) ? (int)f : -1;
	int cw = 0, ch = 0;
	if (sscanf(obs_data_get_string(settings, "cap_size"), "%dx%d", &cw, &ch) != 2 || cw <= 0 || ch <= 0)
		cw = ch = 0;
	const bool gpu_enabled = obs_data_get_bool(settings, "gpu_passthrough");

	populate_camera_cap_props(props, c, manager, cam_id, facing_pref, cw, ch, gpu_enabled,
				  obs_data_get_int(settings, "colorspace"), obs_data_get_int(settings, "color_range"));

	if (own_manager && manager)
		ACameraManager_delete(manager);
	return true;
}

static obs_properties_t *camera2_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	struct camera2_source *c = data;
	struct camera2_info cams[MAX_CAMERAS];

	if (!obs_android_camera_ready()) {
		obs_properties_add_text(props, "bus_state", obs_module_text("BusNotReady"), OBS_TEXT_INFO);
	} else if (!obs_android_camera_has_permission()) {
		obs_properties_add_text(props, "perm_state", obs_module_text("PermissionMissing"), OBS_TEXT_INFO);
		obs_properties_add_button2(props, "request_perm", obs_module_text("RequestPermission"),
					   on_request_permission, c);
	}

	ACameraManager *manager = c ? c->manager : ACameraManager_create();
	const bool own_manager = c ? false : true;
	const int n = manager ? enum_cameras(manager, cams, MAX_CAMERAS) : -1;

	obs_property_t *list = obs_properties_add_list(props, "camera_id", obs_module_text("Camera"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	if (n < 0) {
		obs_property_list_add_string(list, obs_module_text("Camera.EnumFailed"), "");
	} else if (n == 0) {
		obs_property_list_add_string(list, obs_module_text("Camera.NoneAvailable"), "");
	} else {
		for (int i = 0; i < n; i++) {
			char text[CAMERA_ID_LEN + 160];
			char rot[16];
			snprintf(rot, sizeof(rot), "%d", cams[i].orientation);
			if (cams[i].focal_35mm > 0) {
				char mm[16];
				snprintf(mm, sizeof(mm), "%d", cams[i].focal_35mm);
				const char *args[] = {facing_name(cams[i].facing), cams[i].id,
						      lens_kind_name(cams[i].focal_35mm), mm, rot};
				const bool multi = cams[i].logical_multi && cams[i].zoom_min < 0.99f;
				format_locale_args(text, sizeof(text),
						   multi ? "Camera.ItemFormatLensMulti" : "Camera.ItemFormatLens",
						   args, 5);
			} else {
				const char *args[] = {facing_name(cams[i].facing), cams[i].id, rot};
				format_locale_args(text, sizeof(text), "Camera.ItemFormat", args, 3);
			}
			obs_property_list_add_string(list, text, cams[i].id);
		}
		obs_property_list_add_string(list, obs_module_text("Camera.Auto"), "");
	}
	obs_property_set_long_description(list, obs_module_text("Camera.Description"));
	obs_property_set_modified_callback2(list, on_camera_prop_modified, c);

	obs_property_t *facing = obs_properties_add_list(props, "facing", obs_module_text("Facing"),
							 OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(facing, obs_module_text("Facing.Any"), -1);
	obs_property_list_add_int(facing, obs_module_text("Facing.Back"), ACAMERA_LENS_FACING_BACK);
	obs_property_list_add_int(facing, obs_module_text("Facing.Front"), ACAMERA_LENS_FACING_FRONT);
	obs_property_set_modified_callback2(facing, on_camera_prop_modified, c);

	/* 画面旋转：设备侧 ACAMERA_SENSOR_ORIENTATION 只说"传感器装歪多少度"，真正该转多少
	 * 还要叠加当前显示旋转与前置镜像，而本插件没有一条腿去读 Display.getRotation ——
	 * 自动算在本机未必对（猜错就是把正的转歪）。所以给一个显式旋钮，默认"不旋转" =
	 * 与本插件历史行为一致。上面相机下拉里那个"转角 %d°"就是设备报的传感器角度，供参考。 */
	obs_property_t *rot = obs_properties_add_list(props, "rotation", obs_module_text("Rotation"), OBS_COMBO_TYPE_LIST,
						      OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(rot, obs_module_text("Rotation.None"), 0);
	obs_property_list_add_int(rot, obs_module_text("Rotation.90"), 90);
	obs_property_list_add_int(rot, obs_module_text("Rotation.180"), 180);
	obs_property_list_add_int(rot, obs_module_text("Rotation.270"), 270);

	obs_property_t *sizes = obs_properties_add_list(props, "cap_size", obs_module_text("Resolution"),
							OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(sizes, obs_module_text("Resolution.Description"));
	obs_property_set_modified_callback2(sizes, on_camera_prop_modified, c);

	obs_property_t *fpsl = obs_properties_add_list(props, "fps", obs_module_text("FrameRate"), OBS_COMBO_TYPE_LIST,
						       OBS_COMBO_FORMAT_STRING);
	obs_property_set_long_description(fpsl, obs_module_text("FrameRate.Description"));

	obs_property_t *gpu = obs_properties_add_bool(props, "gpu_passthrough", obs_module_text("GpuPassthrough"));
	obs_property_set_long_description(gpu, obs_module_text("GpuPassthrough.Description"));
	obs_property_set_modified_callback2(gpu, on_camera_prop_modified, c);

	obs_property_t *zoom = obs_properties_add_float_slider(props, "zoom_ratio", obs_module_text("ZoomRatio"), 1.0,
							       1.0, 0.05);
	obs_property_set_long_description(zoom, obs_module_text("ZoomRatio.Description"));

	populate_camera_cap_props(props, c, manager, c ? c->camera_id : "", c ? c->facing_pref : -1,
				  c ? c->cap_w_pref : 0, c ? c->cap_h_pref : 0,
				  c ? (os_atomic_load_long(&c->gpu_passthrough_pref) != 0) : true,
				  c ? os_atomic_load_long(&c->color_space_pref) : VIDEO_CS_DEFAULT,
				  c ? os_atomic_load_long(&c->color_range_pref) : VIDEO_RANGE_DEFAULT);

	obs_property_t *cs = obs_properties_add_list(props, "colorspace", obs_module_text("ColorSpace"),
						     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(cs, obs_module_text("ColorSpace.Auto"), VIDEO_CS_DEFAULT);
	obs_property_list_add_int(cs, obs_module_text("ColorSpace.601"), VIDEO_CS_601);
	obs_property_list_add_int(cs, obs_module_text("ColorSpace.709"), VIDEO_CS_709);
	obs_property_set_long_description(cs, obs_module_text("ColorSpace.Description"));
	obs_property_set_modified_callback2(cs, on_camera_prop_modified, c);

	obs_property_t *range = obs_properties_add_list(props, "color_range", obs_module_text("ColorRange"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(range, obs_module_text("ColorRange.CameraDefault"), VIDEO_RANGE_DEFAULT);
	obs_property_list_add_int(range, obs_module_text("ColorRange.Partial"), VIDEO_RANGE_PARTIAL);
	obs_property_list_add_int(range, obs_module_text("ColorRange.Full"), VIDEO_RANGE_FULL);
	obs_property_set_modified_callback2(range, on_camera_prop_modified, c);

	if (c) {
		struct dstr state;
		char asked_fps[128];
		const char *mode_text = os_atomic_load_long(&c->gpu_active) ? obs_module_text("Mode.Gpu")
									    : obs_module_text("Mode.Cpu");
		if (c->s.fps_hi > 0)
			snprintf(asked_fps, sizeof(asked_fps), "%d-%dfps · %s", (int) c->s.fps_lo, (int) c->s.fps_hi,
				 mode_text);
		else
			snprintf(asked_fps, sizeof(asked_fps), "%s · %s", obs_module_text("State.DefaultFps"),
				 mode_text);
		if ((c->s.img.reader || c->s.gpu_reader) && (c->s.session || c->s.high_speed_id > 0)) {
			char wb[16], hb[16], fob[24], fdb[24];
			snprintf(wb, sizeof(wb), "%d", (int) c->s.width);
			snprintf(hb, sizeof(hb), "%d", (int) c->s.height);
			snprintf(fob, sizeof(fob), "%llu", (unsigned long long) c->frames_out);
			snprintf(fdb, sizeof(fdb), "%llu", (unsigned long long) c->frames_dropped);
			const char *args[] = {wb, hb, asked_fps, fob, fdb};
			obs_android_format_locale(&state, obs_module_text("State.Capturing"), args, 5);
		} else if (c->last_error[0]) {
			const char *args[] = {c->last_error};
			obs_android_format_locale(&state, obs_module_text("State.Error"), args, 1);
		} else {
			char fob[24], fdb[24];
			snprintf(fob, sizeof(fob), "%llu", (unsigned long long) c->frames_out);
			snprintf(fdb, sizeof(fdb), "%llu", (unsigned long long) c->frames_dropped);
			const char *args[] = {fob, fdb};
			obs_android_format_locale(&state, obs_module_text("State.Idle"), args, 2);
		}
		obs_properties_add_text(props, "cap_state", state.array ? state.array : "", OBS_TEXT_INFO);
		dstr_free(&state);
	}

	if (own_manager && manager)
		ACameraManager_delete(manager);

	return props;
}

struct obs_source_info camera2_input_info = {
	.id = "android_camera_input",
	.type = OBS_SOURCE_TYPE_INPUT,
	/* 混合架构：默认走 GPU 零拷贝直通（OBS_SOURCE_CUSTOM_DRAW + video_render）；
	 * 手动色彩覆写、启用异步视频滤镜或设备不支持时无缝回退 CPU 异步帧路径（OBS_SOURCE_ASYNC_VIDEO）。 */
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = camera2_getname,
	.create = camera2_create,
	.destroy = camera2_destroy,
	.activate = camera2_activate,
	.deactivate = camera2_deactivate,
	/* f 腿的驱动：交还/重开/失联重建/GPU回退全在这一拍里（见 camera2_video_tick 上面那三条规矩）。 */
	.video_tick = camera2_video_tick,
	.video_render = camera2_video_render,
	.get_width = camera2_get_width,
	.get_height = camera2_get_height,
	.update = camera2_update,
	.get_defaults = camera2_get_defaults,
	.get_properties = camera2_properties,
	.icon_type = OBS_ICON_TYPE_CAMERA,
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-camera", "en-US")

bool obs_module_load(void)
{
	obs_register_source(&camera2_input_info);

	/* obs_register_source 是 void，被拒只会 blog 一声 ⇒ 自己回读，不然会写出
	 * "libobs 已拒绝、模块谎报成功"的假账（A2 实测过那条坑）。 */
	const uint32_t flags = obs_get_source_output_flags("android_camera_input");
	if (!flags) {
		blog(LOG_ERROR, "android-camera: 注册源类型 'android_camera_input' 失败，请查看 libobs 错误日志");
		return false;
	}

	blog(LOG_INFO, "android-camera: 已注册源类型 'android_camera_input'（flags=0x%x）", (unsigned) flags);

	/* 模块加载时就数一遍并打日志 —— 这是 b 腿的验收判据，且它不依赖前端建源，
	 * 所以在没有 UI 参与的一轮里也能读到证据。 */
	ACameraManager *m = ACameraManager_create();
	if (m) {
		struct camera2_info cams[MAX_CAMERAS];
		const int n = enum_cameras(m, cams, MAX_CAMERAS);
		blog(LOG_INFO, "android-camera: 模块加载时检测到 %d 台相机", n);
		ACameraManager_delete(m);
	} else {
		blog(LOG_ERROR, "android-camera: ACameraManager_create() 失败，模块加载时无法枚举相机");
	}
	log_camera_bus_state("模块加载");

	return true;
}
