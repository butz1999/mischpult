/*
 * Feasibility prototype (throwaway, no tests): steps 2 to 4 of the Home
 * Assistant study. Connects to WiFi (credentials from secrets.conf), gets an
 * address by DHCP and connects to the MQTT broker. It announces the on-board
 * RGB LED to Home Assistant as a "light" entity (MQTT discovery), reports its
 * state and sets it from the JSON commands Home Assistant sends. Reconnects
 * by itself when WiFi or the broker connection is lost.
 *
 * Everything runs in the main thread: MQTT has no thread of its own, so the
 * loop has to call mqtt_input() and mqtt_live() often enough.
 */

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

#include <zephyr/data/json.h>
#include <zephyr/device.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/mqtt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi_mgmt.h>

/* The WiFi driver allocates with k_malloc(), so the system heap is the one to
 * watch. */
extern "C" k_heap _system_heap;

LOG_MODULE_REGISTER(ha_mqtt, CONFIG_HA_MQTT_LOG_LEVEL);

/*
 * Topic names are macros on purpose: the discovery message is one string
 * literal that contains them, and adjacent string literals can only be joined
 * by the preprocessor.
 */
#define TOPIC_STATUS    "mischpult/feasibility/status"
#define TOPIC_UPTIME    "mischpult/feasibility/uptime_s"
#define TOPIC_DIAG      "mischpult/feasibility/diag"
#define TOPIC_LED_SET   "mischpult/feasibility/led/set"
#define TOPIC_LED_STATE "mischpult/feasibility/led/state"
#define TOPIC_DISCOVERY "homeassistant/light/mischpult_feasibility_led/config"

namespace
{

/* Pause between connection attempts: starts short, doubles after each failed
 * attempt. */
constexpr int kRetryMinS = 5;
constexpr int kRetryMaxS = 60;
constexpr int kConnackTimeoutMs = 5000;
constexpr int64_t kPublishPeriodMs = 10000;
constexpr char kClientId[] = "mischpult-feasibility";

/* Home Assistant discovery for a JSON light with RGB color (see the MQTT light
 * docs). */
constexpr char kDiscoveryPayload[] = "{\"name\":\"Mischpult LED\","
				     "\"unique_id\":\"mischpult_feasibility_led\","
				     "\"schema\":\"json\","
				     "\"command_topic\":\"" TOPIC_LED_SET "\","
				     "\"state_topic\":\"" TOPIC_LED_STATE "\","
				     "\"availability_topic\":\"" TOPIC_STATUS "\","
				     "\"brightness\":true,"
				     "\"supported_color_modes\":[\"rgb\"],"
				     "\"device\":{\"identifiers\":[\"mischpult_feasibility\"],"
				     "\"name\":\"Mischpult Feasibility\","
				     "\"manufacturer\":\"DIY\",\"model\":\"ESP32-S3 DevKit\"}}";

/* LED */
constexpr auto kStrip = DEVICE_DT_GET(DT_ALIAS(led_strip));
constexpr auto kNumPixels = DT_PROP(DT_ALIAS(led_strip), chain_length);

struct LedState {
	bool on = false;
	uint8_t brightness = 64;
	uint8_t r = 255;
	uint8_t g = 255;
	uint8_t b = 255;
};
LedState led;
bool led_state_dirty = false; /* state must be reported to Home Assistant */

/* The JSON command Home Assistant sends (only the fields we use). */
struct RgbValue {
	int32_t r;
	int32_t g;
	int32_t b;
};
struct LedCommand {
	const char *state;
	int32_t brightness;
	RgbValue color;
};
const json_obj_descr rgb_descr[] = {
	JSON_OBJ_DESCR_PRIM(RgbValue, r, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(RgbValue, g, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_PRIM(RgbValue, b, JSON_TOK_NUMBER),
};
const json_obj_descr command_descr[] = {
	JSON_OBJ_DESCR_PRIM(LedCommand, state, JSON_TOK_STRING),
	JSON_OBJ_DESCR_PRIM(LedCommand, brightness, JSON_TOK_NUMBER),
	JSON_OBJ_DESCR_OBJECT(LedCommand, color, rgb_descr),
};
constexpr int64_t kStateBit = BIT(0);
constexpr int64_t kBrightnessBit = BIT(1);
constexpr int64_t kColorBit = BIT(2);

/* WiFi state, set by the network management thread. */
net_mgmt_event_callback wifi_callback;
net_mgmt_event_callback ipv4_callback;
std::atomic<bool> wifi_connected{false};
std::atomic<bool> has_address{false};

/*
 * Diagnostics for the long-run study (are the dropouts of other WiFi devices
 * caused by this board?). Counters only grow, so a gap while WiFi was down
 * still shows up in the next report.
 */
struct Diagnostics {
	std::atomic<uint32_t> wifi_disconnects{0};
	std::atomic<int> last_disconnect_reason{0};
	std::atomic<uint32_t> dhcp_bound{0}; /* first lease and every renewal */
	std::atomic<uint32_t> mqtt_connects{0};
	std::atomic<uint32_t> mqtt_failures{0}; /* failed connection attempts to the broker */
};
Diagnostics diag;
net_if *wifi_iface = nullptr;

/* MQTT state, only touched from the main thread (callbacks run inside
 * mqtt_input). */
mqtt_client client;
net_sockaddr_in broker;
uint8_t rx_buffer[512];
uint8_t tx_buffer[1024];
char command_buffer[256];
mqtt_utf8 user_name;
mqtt_utf8 password;
mqtt_topic will_topic;
mqtt_utf8 will_message;
bool mqtt_connected = false;
uint16_t next_message_id = 1;

uint8_t clamp_to_byte(int32_t value)
{
	return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
}

uint8_t scale(uint8_t value, uint8_t brightness)
{
	return static_cast<uint8_t>((static_cast<uint16_t>(value) * brightness) / 255U);
}

void apply_led()
{
	std::array<led_rgb, kNumPixels> pixels{};
	if (led.on) {
		pixels.fill({.r = scale(led.r, led.brightness),
			     .g = scale(led.g, led.brightness),
			     .b = scale(led.b, led.brightness)});
	}
	const int rc = led_strip_update_rgb(kStrip, pixels.data(), pixels.size());
	if (rc != 0) {
		LOG_ERR("led_strip_update_rgb failed: %d", rc);
	}
}

/* Parses a command from Home Assistant and applies it. Changes the buffer in
 * place. */
void handle_led_command(char *payload, size_t length)
{
	LedCommand command{};
	const int64_t parsed =
		json_obj_parse(payload, length, command_descr, ARRAY_SIZE(command_descr), &command);
	if (parsed < 0) {
		LOG_ERR("Invalid LED command (JSON error %d)", static_cast<int>(parsed));
		return;
	}

	if ((parsed & kStateBit) != 0) {
		led.on = std::strcmp(command.state, "ON") == 0;
	}
	if ((parsed & kBrightnessBit) != 0) {
		led.brightness = clamp_to_byte(command.brightness);
	}
	if ((parsed & kColorBit) != 0) {
		led.r = clamp_to_byte(command.color.r);
		led.g = clamp_to_byte(command.color.g);
		led.b = clamp_to_byte(command.color.b);
	}

	LOG_INF("LED command: %s, rgb %u/%u/%u, brightness %u", led.on ? "on" : "off", led.r, led.g,
		led.b, led.brightness);
	apply_led();
	led_state_dirty = true;
}

void wifi_event_handler(net_mgmt_event_callback *cb, uint64_t event, net_if *)
{
	switch (event) {
	case NET_EVENT_WIFI_CONNECT_RESULT: {
		const auto *status = static_cast<const wifi_status *>(cb->info);
		if (status->status != 0) {
			LOG_ERR("WiFi connect failed, status %d", status->status);
			wifi_connected = false;
		} else {
			LOG_INF("WiFi connected, waiting for DHCP");
			wifi_connected = true;
		}
		break;
	}
	case NET_EVENT_WIFI_DISCONNECT_RESULT:
		LOG_WRN("WiFi disconnected");
		diag.wifi_disconnects++;
		diag.last_disconnect_reason = static_cast<const wifi_status *>(cb->info)->status;
		wifi_connected = false;
		has_address = false;
		break;
	default:
		break;
	}
}

void ipv4_event_handler(net_mgmt_event_callback *, uint64_t event, net_if *iface)
{
	if (event == NET_EVENT_IPV4_DHCP_BOUND) {
		diag.dhcp_bound++;
		return;
	}
	if (event != NET_EVENT_IPV4_ADDR_ADD) {
		return;
	}

	for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
		const auto &unicast = iface->config.ip.ipv4->unicast[i];
		if (unicast.ipv4.addr_type != NET_ADDR_DHCP) {
			continue;
		}
		char address[NET_IPV4_ADDR_LEN];
		LOG_INF("DHCP address %s", net_addr_ntop(NET_AF_INET, &unicast.ipv4.address.in_addr,
							 address, sizeof(address)));
		has_address = true;
	}
}

int request_wifi_connect(net_if *iface)
{
	wifi_connect_req_params params{};
	params.ssid = reinterpret_cast<const uint8_t *>(CONFIG_APP_WIFI_SSID);
	params.ssid_length = sizeof(CONFIG_APP_WIFI_SSID) - 1;
	params.psk = reinterpret_cast<const uint8_t *>(CONFIG_APP_WIFI_PSK);
	params.psk_length = sizeof(CONFIG_APP_WIFI_PSK) - 1;
	params.security = WIFI_SECURITY_TYPE_PSK;
	params.channel = WIFI_CHANNEL_ANY;
	params.band = WIFI_FREQ_BAND_2_4_GHZ;

	return net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &params, sizeof(params));
}

/* Reads a received PUBLISH completely. Returns the number of bytes, or a
 * negative errno. */
int read_publish_payload(mqtt_client *mqtt, size_t length)
{
	if (length >= sizeof(command_buffer)) {
		LOG_WRN("MQTT message too long (%u bytes), ignored", static_cast<unsigned>(length));
		/* Read and drop it, otherwise the next mqtt_input() would see its remains.
		 */
		char drop[32];
		while (length > 0) {
			const size_t chunk = length < sizeof(drop) ? length : sizeof(drop);
			const int rc = mqtt_read_publish_payload_blocking(mqtt, drop, chunk);
			if (rc < 0) {
				return rc;
			}
			length -= static_cast<size_t>(rc);
		}
		return 0;
	}

	size_t done = 0;
	while (done < length) {
		const int rc = mqtt_read_publish_payload_blocking(mqtt, command_buffer + done,
								  length - done);
		if (rc < 0) {
			return rc;
		}
		done += static_cast<size_t>(rc);
	}
	command_buffer[done] = '\0';
	return static_cast<int>(done);
}

void mqtt_event_handler(mqtt_client *mqtt, const mqtt_evt *event)
{
	switch (event->type) {
	case MQTT_EVT_CONNACK:
		if (event->result != 0) {
			LOG_ERR("MQTT connect refused, result %d", event->result);
			break;
		}
		mqtt_connected = true;
		diag.mqtt_connects++;
		LOG_INF("MQTT connected");
		break;
	case MQTT_EVT_DISCONNECT:
		LOG_WRN("MQTT disconnected, result %d", event->result);
		mqtt_connected = false;
		break;
	case MQTT_EVT_PUBLISH: {
		const auto &publish_param = event->param.publish;
		const int length = read_publish_payload(mqtt, publish_param.message.payload.len);
		if (length > 0) {
			handle_led_command(command_buffer, static_cast<size_t>(length));
		}
		if (publish_param.message.topic.qos == MQTT_QOS_1_AT_LEAST_ONCE) {
			const mqtt_puback_param ack{.message_id = publish_param.message_id};
			mqtt_publish_qos1_ack(mqtt, &ack);
		}
		break;
	}
	case MQTT_EVT_SUBACK:
		LOG_DBG("SUBACK id %u", event->param.suback.message_id);
		break;
	case MQTT_EVT_PUBACK:
		LOG_DBG("PUBACK id %u", event->param.puback.message_id);
		break;
	default:
		break;
	}
}

/* Returns false if the broker address from secrets.conf is not a valid IPv4
 * address. */
bool mqtt_client_setup()
{
	mqtt_client_init(&client);

	broker = {};
	broker.sin_family = NET_AF_INET;
	broker.sin_port = net_htons(CONFIG_APP_MQTT_BROKER_PORT);
	if (net_addr_pton(NET_AF_INET, CONFIG_APP_MQTT_BROKER_HOST, &broker.sin_addr) != 0) {
		LOG_ERR("CONFIG_APP_MQTT_BROKER_HOST is not an IPv4 address");
		return false;
	}

	user_name = {reinterpret_cast<const uint8_t *>(CONFIG_APP_MQTT_USER),
		     sizeof(CONFIG_APP_MQTT_USER) - 1};
	password = {reinterpret_cast<const uint8_t *>(CONFIG_APP_MQTT_PASSWORD),
		    sizeof(CONFIG_APP_MQTT_PASSWORD) - 1};

	/* Last will: the broker tells Home Assistant "offline" if the connection
	 * breaks. */
	will_topic = {};
	will_topic.topic.utf8 = reinterpret_cast<const uint8_t *>(TOPIC_STATUS);
	will_topic.topic.size = sizeof(TOPIC_STATUS) - 1;
	will_topic.qos = MQTT_QOS_1_AT_LEAST_ONCE;
	will_message = {reinterpret_cast<const uint8_t *>("offline"), 7};

	client.broker = &broker;
	client.evt_cb = mqtt_event_handler;
	client.client_id.utf8 = reinterpret_cast<const uint8_t *>(kClientId);
	client.client_id.size = sizeof(kClientId) - 1;
	client.user_name = &user_name;
	client.password = &password;
	client.will_topic = &will_topic;
	client.will_message = &will_message;
	client.will_retain = 1;
	client.protocol_version = MQTT_VERSION_3_1_1;
	client.rx_buf = rx_buffer;
	client.rx_buf_size = sizeof(rx_buffer);
	client.tx_buf = tx_buffer;
	client.tx_buf_size = sizeof(tx_buffer);
	client.transport.type = MQTT_TRANSPORT_NON_SECURE;
	return true;
}

/* Waits for data on the broker socket. Returns true if data is ready. */
bool wait_for_input(int timeout_ms)
{
	zsock_pollfd fds{};
	fds.fd = client.transport.tcp.sock;
	fds.events = ZSOCK_POLLIN;
	const int rc = zsock_poll(&fds, 1, timeout_ms);
	if (rc < 0) {
		LOG_ERR("poll failed: %d", errno);
	}
	return rc > 0;
}

/* Processes incoming data and keep-alive. Returns a negative errno on a broken
 * connection. */
int service_mqtt(int timeout_ms)
{
	if (wait_for_input(timeout_ms)) {
		const int rc = mqtt_input(&client);
		if (rc != 0) {
			return rc;
		}
	}
	const int rc = mqtt_live(&client);
	if (rc != 0 && rc != -EAGAIN) {
		return rc;
	}
	return 0;
}

int publish(const char *topic, const char *payload, mqtt_qos qos, bool retain)
{
	mqtt_publish_param param{};
	param.message.topic.topic.utf8 = reinterpret_cast<const uint8_t *>(topic);
	param.message.topic.topic.size = std::strlen(topic);
	param.message.topic.qos = qos;
	param.message.payload.data = reinterpret_cast<uint8_t *>(const_cast<char *>(payload));
	param.message.payload.len = std::strlen(payload);
	param.message_id = next_message_id++;
	param.retain_flag = retain ? 1 : 0;
	return mqtt_publish(&client, &param);
}

int publish_led_state()
{
	char payload[160];
	std::snprintf(payload, sizeof(payload),
		      "{\"state\":\"%s\",\"color_mode\":\"rgb\",\"color\":{\"r\":%u,\"g\":%u,"
		      "\"b\":%u},\"brightness\":%u}",
		      led.on ? "ON" : "OFF", led.r, led.g, led.b, led.brightness);
	return publish(TOPIC_LED_STATE, payload, MQTT_QOS_0_AT_MOST_ONCE, true);
}

int subscribe_to_commands()
{
	mqtt_topic topic{};
	topic.topic.utf8 = reinterpret_cast<const uint8_t *>(TOPIC_LED_SET);
	topic.topic.size = sizeof(TOPIC_LED_SET) - 1;
	topic.qos = MQTT_QOS_0_AT_MOST_ONCE;

	mqtt_subscription_list list{};
	list.list = &topic;
	list.list_count = 1;
	list.message_id = next_message_id++;
	return mqtt_subscribe(&client, &list);
}

/* Connects to the broker and waits for the CONNACK. */
bool connect_to_broker()
{
	if (!mqtt_client_setup()) {
		return false;
	}
	const int rc = mqtt_connect(&client);
	if (rc != 0) {
		LOG_ERR("mqtt_connect failed: %d", rc);
		return false;
	}
	if (wait_for_input(kConnackTimeoutMs)) {
		mqtt_input(&client);
	}
	if (!mqtt_connected) {
		LOG_ERR("No CONNACK from the broker");
		mqtt_abort(&client);
		return false;
	}
	return true;
}

/*
 * Home Assistant sensors for the diagnostics. All read one JSON message
 * (TOPIC_DIAG) through a value template. Sensors are in the "diagnostic"
 * category, counters are marked total_increasing.
 */
struct DiagSensor {
	const char *key; /* JSON field and part of the unique_id */
	const char *name;
	const char *unit;        /* nullptr: none */
	const char *state_class; /* nullptr: none (text) */
};
constexpr std::array kDiagSensors = {
	DiagSensor{"uptime_s", "Uptime", "s", "total_increasing"},
	DiagSensor{"rssi", "WiFi RSSI", "dBm", "measurement"},
	DiagSensor{"channel", "WiFi channel", nullptr, "measurement"},
	DiagSensor{"bssid", "WiFi access point (BSSID)", nullptr, nullptr},
	DiagSensor{"wifi_disconnects", "WiFi disconnects", nullptr, "total_increasing"},
	DiagSensor{"disconnect_reason", "WiFi last disconnect reason", nullptr, nullptr},
	DiagSensor{"dhcp_bound", "DHCP leases and renewals", nullptr, "total_increasing"},
	DiagSensor{"mqtt_connects", "MQTT connects", nullptr, "total_increasing"},
	DiagSensor{"mqtt_failures", "MQTT failed attempts", nullptr, "total_increasing"},
	DiagSensor{"rx_pkt_free", "Net RX packets free", nullptr, "measurement"},
	DiagSensor{"tx_pkt_free", "Net TX packets free", nullptr, "measurement"},
	DiagSensor{"rx_buf_free", "Net RX buffers free", nullptr, "measurement"},
	DiagSensor{"tx_buf_free", "Net TX buffers free", nullptr, "measurement"},
	DiagSensor{"heap_free", "Heap free", "B", "measurement"},
	DiagSensor{"heap_max_used", "Heap used maximum", "B", "measurement"},
};

/* Shared scratch buffer for the diagnostics messages (main thread only). */
char diag_buffer[640];

int publish_diag_discovery()
{
	for (const auto &sensor : kDiagSensors) {
		char topic[96];
		std::snprintf(topic, sizeof(topic),
			      "homeassistant/sensor/mischpult_feasibility_%s/config", sensor.key);
		char extra[96] = "";
		int n = 0;
		if (sensor.unit != nullptr) {
			n += std::snprintf(extra + n, sizeof(extra) - n,
					   "\"unit_of_measurement\":\"%s\",", sensor.unit);
		}
		if (sensor.state_class != nullptr) {
			n += std::snprintf(extra + n, sizeof(extra) - n, "\"state_class\":\"%s\",",
					   sensor.state_class);
		}
		const int len =
			std::snprintf(diag_buffer, sizeof(diag_buffer),
				      "{\"name\":\"%s\",\"unique_id\":\"mischpult_feasibility_%s\","
				      "\"state_topic\":\"" TOPIC_DIAG "\","
				      "\"value_template\":\"{{ value_json.%s }}\",%s"
				      "\"entity_category\":\"diagnostic\","
				      "\"availability_topic\":\"" TOPIC_STATUS "\","
				      "\"device\":{\"identifiers\":[\"mischpult_feasibility\"]}}",
				      sensor.name, sensor.key, sensor.key, extra);
		if (len <= 0 || static_cast<size_t>(len) >= sizeof(diag_buffer)) {
			LOG_ERR("Discovery for %s does not fit the buffer", sensor.key);
			return -ENOMEM;
		}
		const int rc = publish(topic, diag_buffer, MQTT_QOS_1_AT_LEAST_ONCE, true);
		if (rc != 0) {
			return rc;
		}
	}
	return 0;
}

uint32_t buf_pool_free(net_buf_pool *pool)
{
	return static_cast<uint32_t>(atomic_get(&pool->avail_count));
}

int publish_diag(int64_t now_ms)
{
	wifi_iface_status wifi{};
	if (net_mgmt(NET_REQUEST_WIFI_IFACE_STATUS, wifi_iface, &wifi, sizeof(wifi)) != 0) {
		wifi = {}; /* RSSI 0 and BSSID 00:... mean "no data" */
	}
	k_mem_slab *rx_pkt;
	k_mem_slab *tx_pkt;
	net_buf_pool *rx_buf;
	net_buf_pool *tx_buf;
	net_pkt_get_info(&rx_pkt, &tx_pkt, &rx_buf, &tx_buf);

	sys_memory_stats heap{};
	sys_heap_runtime_stats_get(&_system_heap.heap, &heap);

	const int len = std::snprintf(
		diag_buffer, sizeof(diag_buffer),
		"{\"uptime_s\":%lld,\"rssi\":%d,\"channel\":%u,"
		"\"bssid\":\"%02x:%02x:%02x:%02x:%02x:%02x\","
		"\"wifi_disconnects\":%u,\"disconnect_reason\":%d,\"dhcp_bound\":%u,"
		"\"mqtt_connects\":%u,\"mqtt_failures\":%u,"
		"\"rx_pkt_free\":%u,\"tx_pkt_free\":%u,\"rx_buf_free\":%u,\"tx_buf_"
		"free\":%u,"
		"\"heap_free\":%u,\"heap_max_used\":%u}",
		now_ms / 1000, wifi.rssi, wifi.channel, static_cast<uint8_t>(wifi.bssid[0]),
		static_cast<uint8_t>(wifi.bssid[1]), static_cast<uint8_t>(wifi.bssid[2]),
		static_cast<uint8_t>(wifi.bssid[3]), static_cast<uint8_t>(wifi.bssid[4]),
		static_cast<uint8_t>(wifi.bssid[5]), diag.wifi_disconnects.load(),
		diag.last_disconnect_reason.load(), diag.dhcp_bound.load(),
		diag.mqtt_connects.load(), diag.mqtt_failures.load(),
		k_mem_slab_num_free_get(rx_pkt), k_mem_slab_num_free_get(tx_pkt),
		buf_pool_free(rx_buf), buf_pool_free(tx_buf),
		static_cast<unsigned>(heap.free_bytes),
		static_cast<unsigned>(heap.max_allocated_bytes));
	if (len <= 0 || static_cast<size_t>(len) >= sizeof(diag_buffer)) {
		LOG_ERR("Diagnostics message does not fit the buffer");
		return -ENOMEM;
	}
	return publish(TOPIC_DIAG, diag_buffer, MQTT_QOS_0_AT_MOST_ONCE, false);
}

/* Announces the LED, then serves commands and publishes the uptime while
 * connected. */
void run_session()
{
	/* Order: discovery first, then availability and state, then listen for
	 * commands. */
	if (publish(TOPIC_DISCOVERY, kDiscoveryPayload, MQTT_QOS_1_AT_LEAST_ONCE, true) != 0 ||
	    publish(TOPIC_STATUS, "online", MQTT_QOS_1_AT_LEAST_ONCE, true) != 0 ||
	    publish_led_state() != 0 || publish_diag_discovery() != 0 ||
	    subscribe_to_commands() != 0) {
		LOG_ERR("Announcing the LED to Home Assistant failed");
		mqtt_abort(&client);
		mqtt_connected = false;
		return;
	}
	led_state_dirty = false;

	int64_t last_publish_ms = k_uptime_get();
	while (mqtt_connected && wifi_connected) {
		const int64_t now_ms = k_uptime_get();
		const int64_t until_publish_ms = kPublishPeriodMs - (now_ms - last_publish_ms);
		if (until_publish_ms <= 0) {
			char payload[24];
			std::snprintf(payload, sizeof(payload), "%lld", now_ms / 1000);
			if (publish(TOPIC_UPTIME, payload, MQTT_QOS_0_AT_MOST_ONCE, false) != 0) {
				LOG_ERR("Publishing the uptime failed");
				break;
			}
			if (publish_diag(now_ms) != 0) {
				LOG_ERR("Publishing the diagnostics failed");
				break;
			}
			last_publish_ms = now_ms;
			continue;
		}
		const int keepalive_ms = mqtt_keepalive_time_left(&client);
		const int timeout_ms =
			keepalive_ms < until_publish_ms ? keepalive_ms : until_publish_ms;
		if (service_mqtt(timeout_ms > 0 ? timeout_ms : 1) != 0) {
			LOG_ERR("MQTT connection lost");
			break;
		}
		if (led_state_dirty) {
			led_state_dirty = false;
			if (publish_led_state() != 0) {
				LOG_ERR("Publishing the LED state failed");
				break;
			}
		}
	}

	if (mqtt_connected) {
		mqtt_disconnect(&client, nullptr);
	} else {
		mqtt_abort(&client);
	}
	mqtt_connected = false;
}

} // namespace

int main()
{
	static_assert(sizeof(CONFIG_APP_WIFI_SSID) > 1,
		      "CONFIG_APP_WIFI_SSID is empty, see secrets.conf.example");

	if (!device_is_ready(kStrip)) {
		LOG_ERR("LED strip device %s is not ready", kStrip->name);
		return 0;
	}
	apply_led(); /* LED off at start */

	net_mgmt_init_event_callback(&wifi_callback, wifi_event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_callback);
	net_mgmt_init_event_callback(&ipv4_callback, ipv4_event_handler,
				     NET_EVENT_IPV4_ADDR_ADD | NET_EVENT_IPV4_DHCP_BOUND);
	net_mgmt_add_event_callback(&ipv4_callback);

	net_if *iface = net_if_get_first_wifi();
	wifi_iface = iface;
	if (iface == nullptr) {
		LOG_ERR("No WiFi interface found");
		return 0;
	}

	int retry_s = kRetryMinS;
	while (true) {
		if (!wifi_connected) {
			LOG_INF("Connecting to WiFi");
			const int rc = request_wifi_connect(iface);
			if (rc != 0) {
				LOG_ERR("WiFi connect request failed: %d", rc);
			}
		} else if (has_address) {
			if (connect_to_broker()) {
				run_session();
				retry_s = kRetryMinS;
			} else {
				diag.mqtt_failures++;
				retry_s = retry_s * 2 < kRetryMaxS ? retry_s * 2 : kRetryMaxS;
			}
		}
		k_sleep(K_SECONDS(retry_s));
	}
}
