#pragma once
// Минимальная обёртка над WinSock (плагин рассчитан на Windows).
#include <winsock2.h>
#include <ws2tcpip.h>
#include <atomic>
#include <string>
#include <cstdint>

#pragma comment(lib, "ws2_32.lib")

typedef SOCKET sock_t;

inline void net_init()
{
	static bool done = false;
	if (!done) {
		WSADATA d;
		WSAStartup(MAKEWORD(2, 2), &d);
		done = true;
	}
}

inline void sock_close(sock_t s)
{
	if (s != INVALID_SOCKET) {
		shutdown(s, SD_BOTH);
		closesocket(s);
	}
}

inline sock_t tcp_connect(const std::string &host, uint16_t port, int timeout_ms)
{
	net_init();
	addrinfo hints = {}, *res = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res)
		return INVALID_SOCKET;

	sock_t s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (s == INVALID_SOCKET) {
		freeaddrinfo(res);
		return s;
	}
	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
	int r = connect(s, res->ai_addr, (int)res->ai_addrlen);
	freeaddrinfo(res);
	if (r == SOCKET_ERROR) {
		if (WSAGetLastError() != WSAEWOULDBLOCK) {
			closesocket(s);
			return INVALID_SOCKET;
		}
		fd_set w, e;
		FD_ZERO(&w);
		FD_ZERO(&e);
		FD_SET(s, &w);
		FD_SET(s, &e);
		timeval tv;
		tv.tv_sec = timeout_ms / 1000;
		tv.tv_usec = (timeout_ms % 1000) * 1000;
		int n = select(0, nullptr, &w, &e, &tv);
		if (n <= 0 || FD_ISSET(s, &e)) {
			closesocket(s);
			return INVALID_SOCKET;
		}
	}
	nb = 0;
	ioctlsocket(s, FIONBIO, &nb);
	int one = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
	DWORD to = 2000;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof(to));
	return s;
}

// Читает ровно n байт. false — ошибка/закрытие/остановка/долгое молчание (>max_timeouts*2с).
inline bool recv_all(sock_t s, void *buf, size_t n, const std::atomic<bool> &stop, int max_timeouts = 5)
{
	char *p = (char *)buf;
	int timeouts = 0;
	while (n > 0) {
		if (stop.load())
			return false;
		int r = recv(s, p, (int)n, 0);
		if (r > 0) {
			p += r;
			n -= (size_t)r;
			timeouts = 0;
		} else if (r == 0) {
			return false;
		} else {
			if (WSAGetLastError() == WSAETIMEDOUT) {
				if (++timeouts >= max_timeouts)
					return false;
				continue;
			}
			return false;
		}
	}
	return true;
}

inline bool send_all(sock_t s, const void *buf, size_t n)
{
	const char *p = (const char *)buf;
	while (n > 0) {
		int r = send(s, p, (int)n, 0);
		if (r <= 0)
			return false;
		p += r;
		n -= (size_t)r;
	}
	return true;
}
