#pragma once
// Клиент usbmuxd (на Windows его даёт Apple Mobile Device Support из iTunes / Apple Devices).
// Слушает 127.0.0.1:27015. После успешного Connect сокет превращается в прямой туннель
// до TCP-порта на iPhone.
#include "net.hpp"
#include <string>
#include <vector>

namespace usbmux {

struct Device {
	uint32_t id;
	std::string serial;
};

static const std::atomic<bool> g_never_stop{false};

inline std::string compact(const std::string &s)
{
	std::string o;
	bool in_tag = false;
	for (char c : s) {
		if (c == '<')
			in_tag = true;
		if (!in_tag && (c == '\n' || c == '\r' || c == '\t' || c == ' '))
			continue;
		o.push_back(c);
		if (c == '>')
			in_tag = false;
	}
	return o;
}

inline std::string make_plist(const std::string &type, const std::string &extra)
{
	return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
	       "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
	       "<plist version=\"1.0\"><dict>"
	       "<key>ClientVersionString</key><string>iosvcam</string>"
	       "<key>MessageType</key><string>" + type + "</string>"
	       "<key>ProgName</key><string>iosvcam</string>" + extra + "</dict></plist>";
}

inline bool send_plist(sock_t s, const std::string &xml, uint32_t tag)
{
	uint32_t hdr[4] = {(uint32_t)(16 + xml.size()), 1 /*plist*/, 8 /*plist request*/, tag};
	return send_all(s, hdr, 16) && send_all(s, xml.data(), xml.size());
}

inline bool recv_plist(sock_t s, std::string &out)
{
	uint32_t hdr[4];
	if (!recv_all(s, hdr, 16, g_never_stop, 3))
		return false;
	if (hdr[0] < 16 || hdr[0] > (1u << 20))
		return false;
	out.assign(hdr[0] - 16, '\0');
	if (out.empty())
		return true;
	return recv_all(s, &out[0], out.size(), g_never_stop, 3);
}

inline std::vector<Device> list_devices()
{
	std::vector<Device> devs;
	sock_t s = tcp_connect("127.0.0.1", 27015, 1000);
	if (s == INVALID_SOCKET)
		return devs;
	std::string resp;
	if (send_plist(s, make_plist("ListDevices", ""), 1) && recv_plist(s, resp)) {
		std::string c = compact(resp);
		const std::string usb = "<key>ConnectionType</key><string>USB</string>";
		const std::string kid = "<key>DeviceID</key><integer>";
		const std::string ksn = "<key>SerialNumber</key><string>";
		size_t pos = 0;
		// Ключи в Properties идут по алфавиту: ConnectionType < DeviceID < SerialNumber
		while ((pos = c.find(usb, pos)) != std::string::npos) {
			pos += usb.size();
			size_t a = c.find(kid, pos);
			if (a == std::string::npos)
				break;
			a += kid.size();
			Device d;
			d.id = (uint32_t)strtoul(c.c_str() + a, nullptr, 10);
			size_t b = c.find(ksn, a);
			if (b != std::string::npos) {
				b += ksn.size();
				size_t e = c.find('<', b);
				d.serial = c.substr(b, e - b);
			}
			devs.push_back(d);
		}
	}
	sock_close(s);
	return devs;
}

// Возвращает сокет-туннель к порту на iPhone или INVALID_SOCKET. serial пустой — первое устройство.
inline sock_t connect_device(const std::string &serial, uint16_t port, std::string &err)
{
	auto devs = list_devices();
	const Device *dev = nullptr;
	for (auto &d : devs)
		if (serial.empty() || d.serial == serial) {
			dev = &d;
			break;
		}
	if (!dev) {
		err = "iPhone не найден по USB (установлен ли iTunes / Apple Devices, доверен ли компьютер?)";
		return INVALID_SOCKET;
	}

	sock_t s = tcp_connect("127.0.0.1", 27015, 1000);
	if (s == INVALID_SOCKET) {
		err = "Нет связи с usbmuxd (служба Apple Mobile Device Service не запущена?)";
		return s;
	}
	uint16_t be_port = htons(port);
	std::string extra = "<key>DeviceID</key><integer>" + std::to_string(dev->id) + "</integer>"
	                    "<key>PortNumber</key><integer>" + std::to_string(be_port) + "</integer>";
	std::string resp;
	if (!send_plist(s, make_plist("Connect", extra), 2) || !recv_plist(s, resp)) {
		sock_close(s);
		err = "usbmuxd не ответил";
		return INVALID_SOCKET;
	}
	std::string c = compact(resp);
	const std::string kn = "<key>Number</key><integer>";
	size_t a = c.find(kn);
	long code = (a == std::string::npos) ? -1 : strtol(c.c_str() + a + kn.size(), nullptr, 10);
	if (code != 0) {
		sock_close(s);
		err = (code == 3) ? "Приложение IOSCam на iPhone не запущено (порт закрыт)"
		                  : "usbmuxd отклонил подключение, код " + std::to_string(code);
		return INVALID_SOCKET;
	}
	DWORD to = 2000;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));
	return s;
}

} // namespace usbmux
