// OBS-источник "IOSCam (H.264/HEVC)": принимает поток от приложения IOSCam
// по Wi-Fi (TCP) или по USB (через usbmuxd), декодирует и отдаёт в OBS.
#include "net.hpp" // должен идти до windows.h / obs
#include "usbmux.hpp"
#include "decoder.hpp"

#include <obs-module.h>
#include <media-io/video-io.h>
#include <util/platform.h>

#include <thread>
#include <mutex>
#include <string>
#include <cstring>

OBS_DECLARE_MODULE()

MODULE_EXPORT const char *obs_module_description(void)
{
	return "IOSCam: low-latency iPhone camera source (H.264/HEVC over Wi-Fi or USB)";
}

#define S_MODE "mode"
#define S_IP "ip"
#define S_PORT "port"
#define S_DEVICE "device"
#define S_AUDIO "audio"

static const uint32_t kMagic = 0x49564D31; // 'IVM1'

struct ios_cam {
	obs_source_t *source = nullptr;
	std::thread th;
	std::atomic<bool> stop{false};
	std::mutex sock_mtx;
	sock_t sock = INVALID_SOCKET;

	// настройки (копия, меняется только при остановленном потоке)
	std::string mode = "usb";
	std::string ip = "192.168.0.100";
	std::string serial;
	int port = 5005;
	bool audio = true;

	Decoder dec;
	int sample_rate = 48000;
	bool base_set = false;
	uint64_t base_ns = 0;
	bool warned_fmt = false;
};

static inline uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }

static uint64_t map_ts(ios_cam *c, uint64_t pts_us)
{
	if (!c->base_set) {
		c->base_ns = os_gettime_ns() - pts_us * 1000ULL;
		c->base_set = true;
	}
	return c->base_ns + pts_us * 1000ULL;
}

static void output_frame(ios_cam *c, AVFrame *fr)
{
	bool tenbit = fr->format == AV_PIX_FMT_YUV420P10LE;
	bool jpeg = fr->format == AV_PIX_FMT_YUVJ420P;
	if (fr->format != AV_PIX_FMT_YUV420P && !tenbit && !jpeg) {
		if (!c->warned_fmt) {
			blog(LOG_WARNING, "[ioscam] unsupported pixel format %d", fr->format);
			c->warned_fmt = true;
		}
		return;
	}

	obs_source_frame of = {};
	of.width = (uint32_t)fr->width;
	of.height = (uint32_t)fr->height;
	of.format = tenbit ? VIDEO_FORMAT_I010 : VIDEO_FORMAT_I420;
	for (int i = 0; i < 3; i++) {
		of.data[i] = fr->data[i];
		of.linesize[i] = (uint32_t)fr->linesize[i];
	}
	bool full = jpeg || fr->color_range == AVCOL_RANGE_JPEG;
	video_range_type range = full ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
	bool hlg = tenbit && fr->color_trc == AVCOL_TRC_ARIB_STD_B67;
	video_colorspace cs = hlg ? VIDEO_CS_2100_HLG : VIDEO_CS_709;
	video_format_get_parameters_for_format(cs, range, of.format, of.color_matrix, of.color_range_min,
					       of.color_range_max);
	of.full_range = full;
	if (hlg)
		of.trc = VIDEO_TRC_HLG;
	of.timestamp = os_gettime_ns();
	obs_source_output_video(c->source, &of);
}

static void handle_config(ios_cam *c, const std::string &json)
{
	bool hevc = json.find("\"hevc\"") != std::string::npos;
	size_t p = json.find("\"sampleRate\":");
	if (p != std::string::npos)
		c->sample_rate = atoi(json.c_str() + p + 13);
	if (!c->dec.open(hevc))
		blog(LOG_ERROR, "[ioscam] failed to open %s decoder", hevc ? "HEVC" : "H.264");
	else
		blog(LOG_INFO, "[ioscam] stream: %s, %d Hz", hevc ? "HEVC" : "H.264", c->sample_rate);
}

static void run_session(ios_cam *c, sock_t s)
{
	c->base_set = false;
	c->warned_fmt = false;
	std::vector<uint8_t> buf;
	uint8_t hdr[20];
	while (!c->stop.load()) {
		if (!recv_all(s, hdr, sizeof(hdr), c->stop, 5))
			break;
		if (rd32(hdr) != kMagic)
			break;
		uint8_t type = hdr[4];
		uint32_t len = rd32(hdr + 8);
		uint64_t pts = rd64(hdr + 12);
		if (len > (32u << 20))
			break;
		buf.resize(len);
		if (len && !recv_all(s, buf.data(), len, c->stop, 5))
			break;

		if (type == 1) {
			handle_config(c, std::string((const char *)buf.data(), buf.size()));
		} else if (type == 2) {
			c->dec.decode(buf.data(), buf.size(), [&](AVFrame *f) { output_frame(c, f); });
		} else if (type == 3 && c->audio) {
			obs_source_audio a = {};
			a.data[0] = buf.data();
			a.frames = (uint32_t)(len / 2);
			a.speakers = SPEAKERS_MONO;
			a.format = AUDIO_FORMAT_16BIT;
			a.samples_per_sec = (uint32_t)c->sample_rate;
			a.timestamp = map_ts(c, pts);
			obs_source_output_audio(c->source, &a);
		}
	}
}

static void worker(ios_cam *c)
{
	std::string last_err;
	while (!c->stop.load()) {
		sock_t s = INVALID_SOCKET;
		std::string err;
		if (c->mode == "usb")
			s = usbmux::connect_device(c->serial, (uint16_t)c->port, err);
		else
			s = tcp_connect(c->ip, (uint16_t)c->port, 2000);

		if (s == INVALID_SOCKET) {
			if (err.empty())
				err = "не удалось подключиться к " + c->ip + ":" + std::to_string(c->port);
			if (err != last_err) {
				blog(LOG_WARNING, "[ioscam] %s", err.c_str());
				last_err = err;
			}
			for (int i = 0; i < 10 && !c->stop.load(); i++)
				os_sleep_ms(100);
			continue;
		}
		last_err.clear();
		{
			std::lock_guard<std::mutex> lk(c->sock_mtx);
			c->sock = s;
		}
		blog(LOG_INFO, "[ioscam] connected (%s)", c->mode.c_str());
		run_session(c, s);
		{
			std::lock_guard<std::mutex> lk(c->sock_mtx);
			c->sock = INVALID_SOCKET;
		}
		sock_close(s);
		c->dec.close();
		obs_source_output_video(c->source, nullptr); // убрать застывший кадр
		blog(LOG_INFO, "[ioscam] disconnected");
	}
}

static void stop_worker(ios_cam *c)
{
	c->stop = true;
	{
		std::lock_guard<std::mutex> lk(c->sock_mtx);
		if (c->sock != INVALID_SOCKET)
			shutdown(c->sock, SD_BOTH); // разбудить recv
	}
	if (c->th.joinable())
		c->th.join();
}

static void start_worker(ios_cam *c)
{
	c->stop = false;
	c->th = std::thread(worker, c);
}

static void read_settings(ios_cam *c, obs_data_t *d)
{
	c->mode = obs_data_get_string(d, S_MODE);
	c->ip = obs_data_get_string(d, S_IP);
	c->port = (int)obs_data_get_int(d, S_PORT);
	c->serial = obs_data_get_string(d, S_DEVICE);
	c->audio = obs_data_get_bool(d, S_AUDIO);
}

static const char *ios_cam_name(void *) { return "IOSCam (iPhone, H.264/HEVC)"; }

static void *ios_cam_create(obs_data_t *settings, obs_source_t *source)
{
	net_init();
	auto *c = new ios_cam();
	c->source = source;
	obs_source_set_async_unbuffered(source, true); // минимальная задержка: кадры показываются сразу
	read_settings(c, settings);
	start_worker(c);
	return c;
}

static void ios_cam_destroy(void *data)
{
	auto *c = (ios_cam *)data;
	stop_worker(c);
	c->dec.close();
	delete c;
}

static void ios_cam_update(void *data, obs_data_t *settings)
{
	auto *c = (ios_cam *)data;
	stop_worker(c);
	read_settings(c, settings);
	start_worker(c);
}

static void ios_cam_defaults(obs_data_t *d)
{
	obs_data_set_default_string(d, S_MODE, "usb");
	obs_data_set_default_string(d, S_IP, "192.168.0.100");
	obs_data_set_default_int(d, S_PORT, 5005);
	obs_data_set_default_string(d, S_DEVICE, "");
	obs_data_set_default_bool(d, S_AUDIO, true);
}

static bool mode_modified(obs_properties_t *props, obs_property_t *, obs_data_t *settings)
{
	bool usb = strcmp(obs_data_get_string(settings, S_MODE), "usb") == 0;
	obs_property_set_visible(obs_properties_get(props, S_IP), !usb);
	obs_property_set_visible(obs_properties_get(props, S_DEVICE), usb);
	return true;
}

static obs_properties_t *ios_cam_properties(void *)
{
	obs_properties_t *p = obs_properties_create();

	obs_property_t *m = obs_properties_add_list(p, S_MODE, "Connection", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(m, "USB (cable)", "usb");
	obs_property_list_add_string(m, "Wi-Fi (IP address)", "wifi");
	obs_property_set_modified_callback(m, mode_modified);

	obs_properties_add_text(p, S_IP, "iPhone IP address", OBS_TEXT_DEFAULT);

	obs_property_t *dev = obs_properties_add_list(p, S_DEVICE, "USB device", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(dev, "First available", "");
	for (auto &d : usbmux::list_devices())
		obs_property_list_add_string(dev, d.serial.c_str(), d.serial.c_str());

	obs_properties_add_int(p, S_PORT, "Port", 1, 65535, 1);
	obs_properties_add_bool(p, S_AUDIO, "Receive microphone audio");
	return p;
}

bool obs_module_load(void)
{
	static obs_source_info info = {};
	info.id = "ioscam_source";
	info.type = OBS_SOURCE_TYPE_INPUT;
	info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE;
	info.get_name = ios_cam_name;
	info.create = ios_cam_create;
	info.destroy = ios_cam_destroy;
	info.update = ios_cam_update;
	info.get_defaults = ios_cam_defaults;
	info.get_properties = ios_cam_properties;
	obs_register_source(&info);
	return true;
}
