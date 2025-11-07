#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/heap_listener.h>
#include <zephyr/zbus/zbus.h>

#include <zephyr/net/sntp.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socket_service.h>
#include <arpa/inet.h>
#include <errno.h>

LOG_MODULE_REGISTER(app, LOG_LEVEL_INF);

struct time_msg {
	int64_t seconds;
	uint32_t nanos;
	int64_t monotonic_ms;
	bool synced;
};

/* ===== Canal ZBus ===== */
ZBUS_CHAN_DEFINE(time_channel, struct time_msg, NULL, NULL, ZBUS_OBSERVERS_EMPTY, ZBUS_MSG_INIT(0));

/* ===== Message subscribers (estilo do sample ZBus) ===== */
ZBUS_MSG_SUBSCRIBER_DEFINE(logger_sub);
ZBUS_MSG_SUBSCRIBER_DEFINE(app_sub);

static K_SEM_DEFINE(sntp_async_received, 0, 1);
static void sntp_service_handler(struct net_socket_service_event *pev);

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(service_sntp_async, sntp_service_handler, 1);

/* ---------- Helpers só para LOG ---------- */

static const char *family_to_str(int af)
{
	switch (af) {
	case AF_INET:  return "IPv4";
#ifdef AF_INET6
	case AF_INET6: return "IPv6";
#endif
	default:       return "AF-UNK";
	}
}

static void sockaddr_to_str(const struct sockaddr *sa, char *out, size_t outlen)
{
	if (!sa || !out || outlen == 0) {
		return;
	}

	char ip[INET6_ADDRSTRLEN] = {0};
	uint16_t port = 0;

	if (sa->sa_family == AF_INET) {
		const struct sockaddr_in *v4 = (const struct sockaddr_in *)sa;
		inet_ntop(AF_INET, &v4->sin_addr, ip, sizeof(ip));
		port = ntohs(v4->sin_port);
#ifdef AF_INET6
	} else if (sa->sa_family == AF_INET6) {
		const struct sockaddr_in6 *v6 = (const struct sockaddr_in6 *)sa;
		inet_ntop(AF_INET6, &v6->sin6_addr, ip, sizeof(ip));
		port = ntohs(v6->sin6_port);
#endif
	} else {
		snprintk(out, outlen, "(af=%d)", sa->sa_family);
		return;
	}

	if (sa->sa_family == AF_INET) {
		snprintk(out, outlen, "%s:%u", ip, port);
#ifdef AF_INET6
	} else {
		snprintk(out, outlen, "[%s]:%u", ip, port);
#endif
	}
}

static void format_utc(int64_t sec, uint32_t ns, char *buf, size_t len)
{
	struct tm tm_utc;
	time_t t = (time_t)sec;
	gmtime_r(&t, &tm_utc);
	snprintk(buf, len, "%04d-%02d-%02dT%02d:%02d:%02d.%09uZ",
		 tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
		 tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec, ns);
}

/* ---------------------------------------- */

int dns_query(const char *host, uint16_t port, int family, int socktype,
	      struct sockaddr *addr, socklen_t *addrlen)
{
	struct addrinfo hints = {
		.ai_family = family,
		.ai_socktype = socktype,
	};
	struct addrinfo *res = NULL;
	int rv;

	LOG_INF("[DNS] Resolving host='%s' family=%s socktype=%d port=%u",
		host, family_to_str(family), socktype, port);

	/* Perform DNS query */
	rv = getaddrinfo(host, NULL, &hints, &res);
	if (rv < 0 || res == NULL) {
		LOG_ERR("[DNS] getaddrinfo failed (ret=%d, errno=%d)", rv, errno);
		return (rv < 0) ? rv : -ENOENT;
	}

	/* Store the first result */
	*addr = *res->ai_addr;
	*addrlen = res->ai_addrlen;

	/* Prepare nice printable form */
	char endpoint[80] = {0};
	/* set port in the copied sockaddr for printing/logging */
	if (addr->sa_family == AF_INET) {
		net_sin(addr)->sin_port = htons(port);
#ifdef AF_INET6
	} else if (addr->sa_family == AF_INET6) {
		net_sin6(addr)->sin6_port = htons(port);
#endif
	}
	sockaddr_to_str(addr, endpoint, sizeof(endpoint));

	LOG_INF("[DNS] %s resolved to %s", host, endpoint);

	/* Free the allocated memory */
	freeaddrinfo(res);
	return 0;
}

static void sntp_service_handler(struct net_socket_service_event *pev)
{
	struct sntp_time s_time;
	int rc = sntp_read_async(pev, &s_time);

	if (rc != 0) {
		LOG_ERR("[SNTP][async] read response failed (rc=%d)", rc);
		return;
	}

	sntp_close_async(&service_sntp_async);

	char iso[40];
	format_utc((int64_t)s_time.seconds,
		   (uint32_t)(((int64_t)s_time.fraction * NSEC_PER_SEC) >> 32),
		   iso, sizeof(iso));

	LOG_INF("[SNTP][async] OK epoch=%llu iso=%s", s_time.seconds, iso);

	k_sem_give(&sntp_async_received);
}

static void time_msg_from_sntp(const struct sntp_time *s_time, struct time_msg *new_time)
{
	struct time_msg msg = {
		.seconds = (int64_t)s_time->seconds,
		.nanos = (uint32_t)((int64_t)s_time->fraction * NSEC_PER_SEC) >> 32,
		.monotonic_ms = (int64_t)k_uptime_get(),
		.synced = true,
	};

	*new_time = msg;
}

static void sntp_client_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	LOG_INF("[SNTP] thread started (period=%ds)", CONFIG_APP_SNTP_PERIOD_SEC);

	while (1) {
		const int family = AF_INET;
		const char *family_str = family_to_str(family);
		struct sntp_time s_time;
		struct sntp_ctx ctx;
		struct sockaddr addr;
		socklen_t addrlen;
		int rv;

		/* Get SNTP server */
		rv = dns_query(CONFIG_NET_SAMPLE_SNTP_SERVER_ADDRESS,
			       CONFIG_NET_SAMPLE_SNTP_SERVER_PORT, family, SOCK_DGRAM,
			       &addr, &addrlen);
		if (rv != 0) {
			LOG_ERR("[SNTP] DNS lookup failed (%s) ret=%d — retry in %ds",
				family_str, rv, CONFIG_APP_SNTP_PERIOD_SEC);
			k_sleep(K_SECONDS(CONFIG_APP_SNTP_PERIOD_SEC));
			continue;
		}

		char endpoint[80] = {0};
		sockaddr_to_str(&addr, endpoint, sizeof(endpoint));

		rv = sntp_init(&ctx, &addr, addrlen);
		if (rv < 0) {
			LOG_ERR("[SNTP] init failed (%s) rc=%d endpoint=%s — retry in %ds",
				family_str, rv, endpoint, CONFIG_APP_SNTP_PERIOD_SEC);
			/* sntp_close() is harmless here, but keep the code as-is */
			sntp_close(&ctx);
			k_sleep(K_SECONDS(CONFIG_APP_SNTP_PERIOD_SEC));
			continue;
		}

		LOG_INF("[SNTP] TX request → %s (timeout=%ums)", endpoint, 4 * MSEC_PER_SEC);
		uint32_t t0 = k_uptime_get_32();
		rv = sntp_query(&ctx, 4 * MSEC_PER_SEC, &s_time);
		uint32_t dt = k_uptime_get_32() - t0;

		if (rv < 0) {
			LOG_ERR("[SNTP] query failed rc=%d after %ums — retry in %ds",
				rv, dt, CONFIG_APP_SNTP_PERIOD_SEC);
			sntp_close(&ctx);
			k_sleep(K_SECONDS(CONFIG_APP_SNTP_PERIOD_SEC));
			continue;
		}

		sntp_close(&ctx);

		struct time_msg new_time;
		time_msg_from_sntp(&s_time, &new_time);

		char iso[40];
		format_utc(new_time.seconds, new_time.nanos, iso, sizeof(iso));
		LOG_INF("[SNTP] RX ok epoch=%lld iso=%s rtt=%ums", new_time.seconds, iso, dt);

		int pub = zbus_chan_pub(&time_channel, &new_time, K_NO_WAIT);
		if (pub == 0) {
			LOG_INF("[ZBUS] published to time_channel synced=%d uptime=%lldms",
				new_time.synced, new_time.monotonic_ms);
		} else {
			LOG_WRN("[ZBUS] publish failed ch=time_channel err=%d", pub);
		}

		k_sleep(K_SECONDS(CONFIG_APP_SNTP_PERIOD_SEC));
	}
}

static void logger_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	LOG_INF("[Logger] thread started");

	const struct zbus_channel *chan;
	struct time_msg msg;

	while (1) {
		int err = zbus_sub_wait(&logger_sub, &chan, K_FOREVER);
		if (err) {
			LOG_WRN("[Logger] sub_wait err=%d", err);
			continue;
		}
		if (chan != &time_channel) {
			LOG_WRN("[Logger] ignored msg from unknown channel");
			continue;
		}

		err = zbus_chan_read(&time_channel, &msg, K_NO_WAIT);
		if (err) {
			LOG_WRN("[Logger] chan_read err=%d", err);
			continue;
		}

		char iso[40];
		format_utc(msg.seconds, msg.nanos, iso, sizeof(iso));
		LOG_INF("[Logger] ts=%s epoch=%lld synced=%d uptime=%lldms",
			iso, msg.seconds, msg.synced, msg.monotonic_ms);
	}
}

static void application_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	LOG_INF("[App] thread started");

	const struct zbus_channel *chan;
	struct time_msg msg;
	int64_t last_ms = -1;

	while (1) {
		int err = zbus_sub_wait_msg(&app_sub, &chan, &msg, K_FOREVER);
		if (err) {
			LOG_WRN("[App] sub_wait_msg err=%d", err);
			continue;
		}
		if (chan != &time_channel) {
			LOG_WRN("[App] ignored msg from unknown channel");
			continue;
		}

		char iso[40];
		format_utc(msg.seconds, msg.nanos, iso, sizeof(iso));

		if (last_ms >= 0) {
			int64_t delta = msg.monotonic_ms - last_ms;
			LOG_INF("[App] tick ts=%s Δ=%lldms synced=%d", iso, delta, msg.synced);
		} else {
			LOG_INF("[App] first sync ts=%s synced=%d", iso, msg.synced);
		}

		last_ms = msg.monotonic_ms;
	}
}

#define STACK_SIZE 1536
#define PRIO_SNTP  3
#define PRIO_LOG   4
#define PRIO_APP   4

K_THREAD_STACK_DEFINE(stack_sntp, STACK_SIZE);
K_THREAD_STACK_DEFINE(stack_log, STACK_SIZE);
K_THREAD_STACK_DEFINE(stack_app, STACK_SIZE);

static struct k_thread th_sntp, th_log, th_app;

int main(void)
{
	LOG_INF("[Boot] starting app…");

	k_thread_create(&th_sntp, stack_sntp, STACK_SIZE, sntp_client_thread, NULL, NULL, NULL,
			PRIO_SNTP, 0, K_NO_WAIT);
	k_thread_name_set(&th_sntp, "sntp_client");
	LOG_INF("[Boot] thread 'sntp_client' created");

	k_thread_create(&th_log, stack_log, STACK_SIZE, logger_thread, NULL, NULL, NULL, PRIO_LOG,
			0, K_NO_WAIT);
	k_thread_name_set(&th_log, "logger");
	LOG_INF("[Boot] thread 'logger' created");

	k_thread_create(&th_app, stack_app, STACK_SIZE, application_thread, NULL, NULL, NULL,
			PRIO_APP, 0, K_NO_WAIT);
	k_thread_name_set(&th_app, "application");
	LOG_INF("[Boot] thread 'application' created");

	return 0;
}
