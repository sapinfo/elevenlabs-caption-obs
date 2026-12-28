/*
 * ElevenLabs Captions for OBS
 * Real-time speech-to-text captions using ElevenLabs Scribe v2 API
 *
 * Based on SonioxCaptionPlugin architecture
 * Key differences from Soniox:
 *   - WebSocket URL: wss://api.elevenlabs.io/v1/speech-to-text/realtime
 *   - Auth: xi-api-key header (not in config JSON)
 *   - Audio: JSON + base64 (not raw binary PCM)
 *   - Config: query parameters (not initial JSON message)
 *   - Responses: message_type field (not tokens array)
 *   - Supports pcm_48000 natively (no downsampling needed)
 *
 * Threads:
 *   - UI / hotkey / render (update): start, stop, test, update, destroy, all under control_mutex
 *   - audio: audio_capture_callback, batches PCM and sends it
 *   - tick (one per session): flushes audio gaps, keeps the connection alive
 *   - WebSocket: message callbacks, read only the session snapshot
 * stop() order: remove audio callback -> join tick thread -> stop WebSocket.
 */

#include <obs-module.h>
#include <media-io/audio-resampler.h>
#include <plugin-support.h>

#include <ixwebsocket/IXWebSocket.h>
#include <ixwebsocket/IXSocketTLSOptions.h>
#include <nlohmann/json.hpp>

#ifdef __APPLE__
#include <Security/Security.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

// Compile-time override lets tools/headless point the plugin at a local mock server
#ifndef ELEVENLABS_WS_URL
#define ELEVENLABS_WS_URL "wss://api.elevenlabs.io/v1/speech-to-text/realtime"
#endif

static constexpr int SAMPLE_RATE = 48000;
// ElevenLabs recommends 0.1-1 s per chunk; OBS delivers ~21 ms at a time
static constexpr size_t CHUNK_SAMPLES = SAMPLE_RATE / 10;
// No audio for this long (muted / stopped source) -> send silence so the server VAD can commit
static constexpr int64_t AUDIO_GAP_MS = 500;
// The server closes the connection after 15 s without any client message
static constexpr int64_t KEEPALIVE_INTERVAL_MS = 5000;
static constexpr int TICK_INTERVAL_MS = 250;
// Drop audio when the network cannot keep up (~8 s of base64 audio)
static constexpr size_t MAX_BUFFERED_BYTES = 1024 * 1024;

// --- Base64 encoder (for audio chunks) ---
static const char b64_table[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static std::string base64_encode(const uint8_t *data, size_t len)
{
	std::string result;
	result.reserve(((len + 2) / 3) * 4);

	for (size_t i = 0; i < len; i += 3) {
		uint32_t n = static_cast<uint32_t>(data[i]) << 16;
		if (i + 1 < len)
			n |= static_cast<uint32_t>(data[i + 1]) << 8;
		if (i + 2 < len)
			n |= static_cast<uint32_t>(data[i + 2]);

		result.push_back(b64_table[(n >> 18) & 0x3F]);
		result.push_back(b64_table[(n >> 12) & 0x3F]);
		result.push_back((i + 1 < len) ? b64_table[(n >> 6) & 0x3F] : '=');
		result.push_back((i + 2 < len) ? b64_table[n & 0x3F] : '=');
	}
	return result;
}

// Connection settings. The active session works on a copy taken at start.
struct session_config {
	std::string api_key;
	std::string language{"ko"};
	float vad_threshold{0.4f};
	float vad_silence_secs{0.4f};
};

struct text_style {
	int font_size{48};
	std::string font_face;
	std::string font_style{"Regular"};
	int font_flags{0};
	uint32_t color1{0xFFFFFFFF}; // ABGR (OBS internal format)
	uint32_t color2{0xFFFFFFFF};
	bool outline{false};
	bool drop_shadow{false};
	int custom_width{0};
	bool word_wrap{false};
};

// --- Source data structure ---
struct elevenlabs_caption_data {
	obs_source_t *source{nullptr};
	obs_source_t *text_source{nullptr};

	// Hotkey
	obs_hotkey_id hotkey_id{OBS_INVALID_HOTKEY_ID};

	// Serializes start/stop/test/update/destroy (UI, hotkey and render threads)
	std::mutex control_mutex;

	// Guarded by control_mutex
	session_config settings;
	std::string audio_source_name;
	obs_source_t *audio_source{nullptr};
	std::unique_ptr<ix::WebSocket> test_websocket; // separate from the live session

	// Live session. Written only while no other session thread is running.
	session_config session;
	std::unique_ptr<ix::WebSocket> websocket;
	audio_resampler_t *resampler{nullptr}; // OBS SR/layout -> 48kHz mono s16le
	std::atomic<bool> connected{false};
	std::atomic<bool> captioning{false};
	std::atomic<bool> stopping{false};
	std::atomic<bool> fatal_error{false};  // server rejected the session, reconnecting is pointless
	std::atomic<bool> test_running{false}; // keeps update() from overwriting the test result
	int error_retries{0};                  // WebSocket thread only

	// Outgoing audio, shared by the audio thread and the tick thread
	std::mutex send_mutex;
	std::vector<int16_t> pcm;
	int64_t last_audio_ms{0};
	int64_t last_send_ms{0};
	bool gap_flushed{false};
	bool dropping{false};

	// Tick thread; the condition variable also interrupts the reconnect delay
	std::thread tick_thread;
	std::mutex wait_mutex;
	std::condition_variable wait_cv;

	// Caption state (WebSocket thread only while captioning)
	std::string committed_buffer;
	int turn_count{0};

	// What is on screen
	std::mutex display_mutex;
	text_style style;
	std::string shown_text;
};

static int64_t now_ms()
{
	return std::chrono::duration_cast<std::chrono::milliseconds>(
		       std::chrono::steady_clock::now().time_since_epoch())
		.count();
}

// --- TLS ---
#ifdef __APPLE__
// IXWebSocket's mbedTLS backend can only read the system CA store on Windows, so
// hand it the keychain root certificates as an in-memory PEM bundle.
static const std::string &macos_root_ca_pem()
{
	static const std::string pem = [] {
		std::string out;
		CFArrayRef anchors = nullptr;
		if (SecTrustCopyAnchorCertificates(&anchors) != errSecSuccess || !anchors)
			return out;
		CFDataRef exported = nullptr;
		if (SecItemExport(anchors, kSecFormatPEMSequence, 0, nullptr, &exported) == errSecSuccess &&
		    exported) {
			out.assign(reinterpret_cast<const char *>(CFDataGetBytePtr(exported)),
				   (size_t)CFDataGetLength(exported));
			CFRelease(exported);
		}
		CFRelease(anchors);
		return out;
	}();
	return pem;
}
#endif

static void configure_tls(ix::WebSocket *ws)
{
#ifdef __APPLE__
	const std::string &pem = macos_root_ca_pem();
	if (pem.empty()) {
		obs_log(LOG_WARNING, "Could not load keychain root certificates, TLS will fail");
		return;
	}
	ix::SocketTLSOptions tls;
	tls.caFile = pem;
	ws->setTLSOptions(tls);
#else
	(void)ws; // Windows: system store via mbedTLS, Linux: OpenSSL default paths
#endif
}

// --- Text display ---
// Caller holds display_mutex
static void push_text_locked(elevenlabs_caption_data *data)
{
	if (!data->text_source)
		return;
	const text_style &st = data->style;

	obs_data_t *font = obs_data_create();
	obs_data_set_string(font, "face", st.font_face.c_str());
	obs_data_set_int(font, "size", st.font_size);
	obs_data_set_string(font, "style", st.font_style.c_str());
	obs_data_set_int(font, "flags", st.font_flags);

	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "text", data->shown_text.c_str());
	obs_data_set_obj(s, "font", font);

#ifdef _WIN32
	// text_gdiplus properties
	obs_data_set_int(s, "color", st.color1);
	obs_data_set_int(s, "opacity", 100);
	obs_data_set_bool(s, "outline", st.outline);
	obs_data_set_int(s, "outline_size", 4);
	obs_data_set_int(s, "outline_color", 0x000000);
	obs_data_set_int(s, "outline_opacity", 100);
	if (st.custom_width > 0) {
		// gdiplus uses the extents as the exact source size, so cy=0 would render
		// nothing. Reserve a box three lines high.
		obs_data_set_bool(s, "extents", true);
		obs_data_set_int(s, "extents_cx", st.custom_width);
		obs_data_set_int(s, "extents_cy", (int)(st.font_size * 1.4 * 3));
		obs_data_set_bool(s, "extents_wrap", st.word_wrap);
	} else {
		obs_data_set_bool(s, "extents", false);
	}
#else
	// text_ft2_source_v2 properties
	obs_data_set_int(s, "color1", st.color1);
	obs_data_set_int(s, "color2", st.color2);
	obs_data_set_bool(s, "outline", st.outline);
	obs_data_set_bool(s, "drop_shadow", st.drop_shadow);
	obs_data_set_int(s, "custom_width", st.custom_width);
	obs_data_set_bool(s, "word_wrap", st.word_wrap);
#endif

	obs_source_update(data->text_source, s);

	obs_data_release(font);
	obs_data_release(s);
}

static void update_text_display(elevenlabs_caption_data *data, const std::string &text)
{
	std::lock_guard<std::mutex> lock(data->display_mutex);
	data->shown_text = text;
	push_text_locked(data);
}

// Re-apply the style to whatever is on screen
static void refresh_text_style(elevenlabs_caption_data *data)
{
	std::lock_guard<std::mutex> lock(data->display_mutex);
	push_text_locked(data);
}

// --- Audio sending ---
// Caller holds send_mutex
static void send_pcm_locked(elevenlabs_caption_data *data, const int16_t *samples, size_t count)
{
	if (data->websocket->bufferedAmount() > MAX_BUFFERED_BYTES) {
		if (!data->dropping)
			obs_log(LOG_WARNING, "Network too slow, dropping audio");
		data->dropping = true;
		return;
	}
	data->dropping = false;

	json m;
	m["message_type"] = "input_audio_chunk";
	m["audio_base_64"] = base64_encode(reinterpret_cast<const uint8_t *>(samples), count * sizeof(int16_t));
	m["commit"] = false;
	m["sample_rate"] = SAMPLE_RATE;
	data->websocket->send(m.dump());
	data->last_send_ms = now_ms();
}

static void audio_capture_callback(void *param, obs_source_t *, const struct audio_data *audio, bool muted)
{
	auto *data = static_cast<elevenlabs_caption_data *>(param);

	// While muted nothing is sent from here; the tick thread keeps the session alive
	if (!data->connected || muted || !audio->data[0] || audio->frames == 0)
		return;

	uint8_t *output[MAX_AV_PLANES] = {0};
	uint32_t out_frames = 0;
	uint64_t ts_offset = 0;
	bool ok = audio_resampler_resample(data->resampler, output, &out_frames, &ts_offset,
					   reinterpret_cast<const uint8_t *const *>(audio->data), audio->frames);
	if (!ok || out_frames == 0 || !output[0])
		return;

	const auto *samples = reinterpret_cast<const int16_t *>(output[0]);
	std::lock_guard<std::mutex> lock(data->send_mutex);
	data->last_audio_ms = now_ms();
	data->gap_flushed = false;
	data->pcm.insert(data->pcm.end(), samples, samples + out_frames);
	if (data->pcm.size() >= CHUNK_SAMPLES) {
		send_pcm_locked(data, data->pcm.data(), data->pcm.size());
		data->pcm.clear();
	}
}

// --- Tick thread: finish the sentence on an audio gap, keep the connection alive ---
static void tick_loop(elevenlabs_caption_data *data)
{
	std::unique_lock<std::mutex> wait_lock(data->wait_mutex);
	while (!data->wait_cv.wait_for(wait_lock, std::chrono::milliseconds(TICK_INTERVAL_MS),
				       [data] { return data->stopping.load(); })) {
		if (!data->connected)
			continue;

		std::lock_guard<std::mutex> lock(data->send_mutex);
		const int64_t now = now_ms();
		if (!data->gap_flushed && now - data->last_audio_ms >= AUDIO_GAP_MS) {
			// The server VAD never sees the pause when audio simply stops, which would
			// leave a partial caption on screen. Send the pause explicitly.
			data->gap_flushed = true;
			size_t silence = (size_t)((data->session.vad_silence_secs + 0.5f) * SAMPLE_RATE);
			data->pcm.resize(data->pcm.size() + silence, 0);
			for (size_t pos = 0; pos < data->pcm.size(); pos += SAMPLE_RATE / 2)
				send_pcm_locked(data, data->pcm.data() + pos,
						(std::min<size_t>)(SAMPLE_RATE / 2, data->pcm.size() - pos));
			data->pcm.clear();
		} else if (now - data->last_send_ms >= KEEPALIVE_INTERVAL_MS) {
			const std::vector<int16_t> silence(CHUNK_SAMPLES, 0);
			send_pcm_locked(data, silence.data(), silence.size());
			// Also paces retries while the send queue is full
			data->last_send_ms = now;
		}
	}
}

// --- Server messages (WebSocket thread) ---

// Errors that will come back unchanged on every reconnect
static bool is_fatal_error(const std::string &type)
{
	return type == "auth_error" || type == "quota_exceeded" || type == "unaccepted_terms" ||
	       type == "invalid_request";
}

static void give_up(elevenlabs_caption_data *data, ix::WebSocket *ws, const std::string &reason)
{
	data->fatal_error = true;
	ws->disableAutomaticReconnection();
	update_text_display(data, "Error: " + reason);
}

static void handle_elevenlabs_message(elevenlabs_caption_data *data, ix::WebSocket *ws, const std::string &msg_str)
{
	try {
		json resp = json::parse(msg_str);
		std::string msg_type = resp.value("message_type", "");

		if (msg_type == "session_started") {
			obs_log(LOG_INFO, "Session started: %s", resp.value("session_id", "").c_str());
			update_text_display(data, "Listening...");
			return;
		}

		// Partial transcript (real-time interim), shown after the last committed segment
		if (msg_type == "partial_transcript") {
			std::string text = resp.value("text", "");
			if (text.empty())
				return;
			std::string display = data->committed_buffer;
			if (!display.empty() && text.front() != ' ')
				display += ' ';
			display += text;
			display.erase(0, display.find_first_not_of(' '));
			update_text_display(data, display);
			return;
		}

		// Committed transcript (finalized) replaces everything on screen
		if (msg_type == "committed_transcript") {
			std::string text = resp.value("text", "");
			if (text.empty())
				return;
			data->error_retries = 0;
			data->turn_count++;
			obs_log(LOG_INFO, "[Turn %d] %s", data->turn_count, text.c_str());
			data->committed_buffer = text;
			update_text_display(data, text);
			return;
		}

		if (msg_type == "warning") {
			obs_log(LOG_WARNING, "ElevenLabs warning: %s", resp.value("warning", "").c_str());
			return;
		}

		if (resp.contains("error")) {
			std::string err = resp.value("error", "Unknown error");
			obs_log(LOG_ERROR, "ElevenLabs error (%s): %s", msg_type.c_str(), err.c_str());
			// Bad input frames are reported without ending the session
			if (msg_type == "input_error")
				return;
			data->connected = false;
			if (is_fatal_error(msg_type)) {
				give_up(data, ws, err);
				ws->close();
				return;
			}
			// The server ends the session after an error and IXWebSocket would reconnect
			// at once, so wait here (3, 6, 12, 24, 30 s). Stop interrupts the wait.
			// A long session reaching its time limit is normal: reconnect right away.
			if (msg_type != "session_time_limit_exceeded") {
				static constexpr int delays[] = {3, 6, 12, 24, 30};
				const int delay = delays[data->error_retries];
				if (data->error_retries < 4)
					data->error_retries++;
				update_text_display(data, "Reconnecting: " + err);
				std::unique_lock<std::mutex> lock(data->wait_mutex);
				data->wait_cv.wait_for(lock, std::chrono::seconds(delay),
						       [data] { return data->stopping.load(); });
			}
			ws->close();
		}
	} catch (const std::exception &e) {
		obs_log(LOG_WARNING, "JSON parse error: %s", e.what());
	}
}

// --- Stop captioning (caller holds control_mutex) ---
static void stop_captioning(elevenlabs_caption_data *data)
{
	if (!data->captioning)
		return;

	data->captioning = false;
	data->connected = false;
	{
		std::lock_guard<std::mutex> lock(data->wait_mutex);
		data->stopping = true;
	}
	data->wait_cv.notify_all();

	// 1. No more audio callbacks after this returns
	obs_source_remove_audio_capture_callback(data->audio_source, audio_capture_callback, data);
	obs_source_release(data->audio_source);
	data->audio_source = nullptr;

	// 2. No more ticks
	data->tick_thread.join();

	// 3. Only the WebSocket thread is left
	data->websocket->stop();
	data->websocket.reset();

	audio_resampler_destroy(data->resampler);
	data->resampler = nullptr;

	data->stopping = false;
	update_text_display(data, "ElevenLabs Captions Ready!");
	obs_log(LOG_INFO, "Captioning stopped");
}

// --- Build WebSocket URL with query parameters ---
static std::string build_ws_url(const session_config &cfg)
{
	std::string url = ELEVENLABS_WS_URL;
	url += "?model_id=scribe_v2_realtime";
	url += "&audio_format=pcm_48000";
	url += "&commit_strategy=vad";
	url += "&language_code=" + cfg.language;

	// VAD parameters
	char buf[64];
	snprintf(buf, sizeof(buf), "%.1f", cfg.vad_silence_secs);
	url += "&vad_silence_threshold_secs=";
	url += buf;

	snprintf(buf, sizeof(buf), "%.1f", cfg.vad_threshold);
	url += "&vad_threshold=";
	url += buf;

	return url;
}

static std::unique_ptr<ix::WebSocket> make_websocket(const session_config &cfg)
{
	auto ws = std::make_unique<ix::WebSocket>();
	ws->setUrl(build_ws_url(cfg));
	configure_tls(ws.get());
	ix::WebSocketHttpHeaders headers;
	headers["xi-api-key"] = cfg.api_key;
	ws->setExtraHeaders(headers);
	ws->setHandshakeTimeout(10);
	return ws;
}

static void stop_test_connection(elevenlabs_caption_data *data)
{
	data->test_websocket.reset(); // joins its thread
	data->test_running = false;
}

// --- Start captioning (caller holds control_mutex) ---
static void start_captioning(elevenlabs_caption_data *data)
{
	stop_captioning(data);
	stop_test_connection(data);

	if (data->settings.api_key.empty()) {
		update_text_display(data, "[Enter API Key first!]");
		return;
	}

	obs_source_t *audio_src = obs_get_source_by_name(data->audio_source_name.c_str());
	if (!audio_src) {
		update_text_display(data, "[Select Audio Source!]");
		return;
	}

	// Resample from the OBS project format to 48kHz mono s16le, with proper
	// anti-aliasing and downmix
	struct obs_audio_info oai = {};
	if (!obs_get_audio_info(&oai)) {
		oai.samples_per_sec = 48000;
		oai.speakers = SPEAKERS_STEREO;
	}
	struct resample_info src_info = {};
	src_info.samples_per_sec = oai.samples_per_sec;
	src_info.format = AUDIO_FORMAT_FLOAT_PLANAR;
	src_info.speakers = oai.speakers;
	struct resample_info dst_info = {};
	dst_info.samples_per_sec = SAMPLE_RATE;
	dst_info.format = AUDIO_FORMAT_16BIT;
	dst_info.speakers = SPEAKERS_MONO;

	data->resampler = audio_resampler_create(&dst_info, &src_info);
	if (!data->resampler) {
		obs_log(LOG_ERROR, "Failed to create audio resampler (%u Hz -> 48 kHz)", oai.samples_per_sec);
		update_text_display(data, "Error: audio resampler init failed");
		obs_source_release(audio_src);
		return;
	}
	obs_log(LOG_INFO, "Audio resampler: %u Hz (%d ch) -> 48000 Hz mono", oai.samples_per_sec, (int)oai.speakers);

	update_text_display(data, "Connecting...");

	data->session = data->settings;
	data->fatal_error = false;
	data->error_retries = 0;
	data->committed_buffer.clear();
	data->turn_count = 0;

	data->websocket = make_websocket(data->session);
	ix::WebSocket *ws = data->websocket.get();
	ws->enableAutomaticReconnection();
	ws->setMinWaitBetweenReconnectionRetries(3000);
	ws->setMaxWaitBetweenReconnectionRetries(30000);
	// Detects a dead network (e.g. Wi-Fi drop), which otherwise goes unnoticed for minutes
	ws->setPingInterval(15);

	ws->setOnMessageCallback([data, ws](const ix::WebSocketMessagePtr &msg) {
		switch (msg->type) {
		case ix::WebSocketMessageType::Open: {
			obs_log(LOG_INFO, "ElevenLabs WebSocket connected");
			data->committed_buffer.clear();
			std::lock_guard<std::mutex> lock(data->send_mutex);
			data->pcm.clear();
			data->last_audio_ms = data->last_send_ms = now_ms();
			data->gap_flushed = false;
			data->connected = true;
			break;
		}

		case ix::WebSocketMessageType::Message:
			handle_elevenlabs_message(data, ws, msg->str);
			break;

		case ix::WebSocketMessageType::Error: {
			const int status = msg->errorInfo.http_status;
			obs_log(LOG_ERROR, "WS error: %s (status=%d)", msg->errorInfo.reason.c_str(), status);
			data->connected = false;
			if (data->stopping)
				break;
			// Rejected during the handshake: retrying cannot help, except for timeouts
			// and rate limits
			if (status >= 400 && status < 500 && status != 408 && status != 429)
				give_up(data, ws, msg->errorInfo.reason);
			else
				update_text_display(data, "Error: " + msg->errorInfo.reason);
			break;
		}

		// May also run on the audio or tick thread when a send fails: must not take
		// send_mutex or wait here
		case ix::WebSocketMessageType::Close:
			obs_log(LOG_INFO, "WS closed (code=%d, reason=%s)", msg->closeInfo.code,
				msg->closeInfo.reason.c_str());
			data->connected = false;
			if (!data->stopping && !data->fatal_error)
				update_text_display(data, msg->closeInfo.reason.empty() ? "Connection closed"
											: msg->closeInfo.reason);
			break;

		default:
			break;
		}
	});

	data->audio_source = audio_src;
	data->captioning = true;
	data->tick_thread = std::thread(tick_loop, data);
	obs_source_add_audio_capture_callback(audio_src, audio_capture_callback, data);
	ws->start();
	obs_log(LOG_INFO, "Caption started, waiting for connection...");
}

// --- Test connection without audio (caller holds control_mutex) ---
static void test_connection(elevenlabs_caption_data *data)
{
	stop_test_connection(data);

	if (data->settings.api_key.empty()) {
		update_text_display(data, "[Enter API Key first!]");
		return;
	}

	update_text_display(data, "Testing connection...");

	data->test_running = true;
	data->test_websocket = make_websocket(data->settings);
	ix::WebSocket *ws = data->test_websocket.get();
	ws->disableAutomaticReconnection();

	// The callback runs on the WebSocket's own thread, where stop() would join itself.
	// close() does not block, and the thread ends by itself as reconnection is off.
	ws->setOnMessageCallback([data, ws, done = false](const ix::WebSocketMessagePtr &msg) mutable {
		switch (msg->type) {
		// Open only means the server is reachable; the key is confirmed by session_started
		case ix::WebSocketMessageType::Message: {
			json resp = json::parse(msg->str, nullptr, false);
			if (done || !resp.is_object())
				break;
			if (resp.contains("error")) {
				const json &err = resp["error"];
				update_text_display(data, "Error: " + (err.is_string() ? err.get<std::string>()
										       : err.dump()));
				obs_log(LOG_WARNING, "Test connection: rejected");
			} else if (resp.contains("message_type") && resp["message_type"] == "session_started") {
				update_text_display(data, "Connected OK! (test finished, disconnected)");
				obs_log(LOG_INFO, "Test connection: OK");
			} else {
				break;
			}
			done = true;
			ws->close();
			break;
		}
		case ix::WebSocketMessageType::Error:
			update_text_display(data, "Error: " + msg->errorInfo.reason);
			data->test_running = false;
			break;
		case ix::WebSocketMessageType::Close:
			if (!done)
				update_text_display(data, "Test: Disconnected");
			data->test_running = false;
			break;
		default:
			break;
		}
	});

	ws->start();
}

// Centralized settings -> data loader. Used by create(), update(), buttons and hotkey.
// Any new settings field belongs here (and only here) so all entry points stay in sync.
// Caller holds control_mutex.
static void load_settings_into_data(elevenlabs_caption_data *data, obs_data_t *settings)
{
	data->settings.api_key = obs_data_get_string(settings, "api_key");
	data->settings.language = obs_data_get_string(settings, "language");
	data->settings.vad_threshold = (float)obs_data_get_double(settings, "vad_threshold");
	data->settings.vad_silence_secs = (float)obs_data_get_double(settings, "vad_silence_secs");
	data->audio_source_name = obs_data_get_string(settings, "audio_source");

	std::lock_guard<std::mutex> lock(data->display_mutex);
	text_style &st = data->style;
	obs_data_t *font_obj = obs_data_get_obj(settings, "font");
	if (font_obj) {
		st.font_face = obs_data_get_string(font_obj, "face");
		st.font_style = obs_data_get_string(font_obj, "style");
		st.font_size = (int)obs_data_get_int(font_obj, "size");
		st.font_flags = (int)obs_data_get_int(font_obj, "flags");
		obs_data_release(font_obj);
	}
	st.color1 = (uint32_t)obs_data_get_int(settings, "color1");
	st.color2 = (uint32_t)obs_data_get_int(settings, "color2");
	st.outline = obs_data_get_bool(settings, "outline");
	st.drop_shadow = obs_data_get_bool(settings, "drop_shadow");
	st.custom_width = (int)obs_data_get_int(settings, "custom_width");
	st.word_wrap = obs_data_get_bool(settings, "word_wrap");
}

static void reload_settings(elevenlabs_caption_data *data)
{
	obs_data_t *settings = obs_source_get_settings(data->source);
	load_settings_into_data(data, settings);
	obs_data_release(settings);
}

static void toggle_captioning(elevenlabs_caption_data *data)
{
	reload_settings(data);
	if (data->captioning)
		stop_captioning(data);
	else
		start_captioning(data);
}

// --- Hotkey: Toggle Start/Stop ---
static void hotkey_toggle_caption(void *private_data, obs_hotkey_id, obs_hotkey_t *, bool pressed)
{
	if (!pressed)
		return;
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);
	toggle_captioning(data);
}

// --- OBS Callbacks ---

static const char *elevenlabs_caption_get_name(void *)
{
	return "ElevenLabs Captions";
}

static void *elevenlabs_caption_create(obs_data_t *settings, obs_source_t *source)
{
	auto *data = new elevenlabs_caption_data();
	data->source = source;
	load_settings_into_data(data, settings);

	obs_data_t *ts = obs_data_create();
	obs_data_set_string(ts, "text", "ElevenLabs Captions Ready!");
#ifdef _WIN32
	data->text_source = obs_source_create_private("text_gdiplus", "elevenlabs_text", ts);
#else
	data->text_source = obs_source_create_private("text_ft2_source_v2", "elevenlabs_text", ts);
#endif
	obs_data_release(ts);

	data->hotkey_id = obs_hotkey_register_source(source, "elevenlabs_toggle_caption",
						     "Toggle ElevenLabs Captions",
						     hotkey_toggle_caption, data);

	obs_log(LOG_INFO, "caption source created");
	return data;
}

static void elevenlabs_caption_destroy(void *private_data)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	// Unregister first so no hotkey callback can enter while tearing down
	if (data->hotkey_id != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(data->hotkey_id);
	{
		std::lock_guard<std::mutex> lock(data->control_mutex);
		stop_captioning(data);
		stop_test_connection(data);
	}
	if (data->text_source)
		obs_source_release(data->text_source);
	delete data;
}

static void elevenlabs_caption_update(void *private_data, obs_data_t *settings)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	load_settings_into_data(data, settings);

	if (data->captioning || data->test_running)
		refresh_text_style(data);
	else if (data->settings.api_key.empty())
		update_text_display(data, "[Set API Key in Properties]");
	else
		update_text_display(data, "ElevenLabs Captions Ready!");
}

// --- Button callbacks ---
static bool on_test_clicked(obs_properties_t *, obs_property_t *, void *private_data)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	if (data->captioning) {
		obs_log(LOG_INFO, "Test connection ignored: captioning is running");
		return false;
	}

	reload_settings(data);
	test_connection(data);
	return false;
}

static bool on_start_stop_clicked(obs_properties_t *, obs_property_t *property, void *private_data)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	std::lock_guard<std::mutex> lock(data->control_mutex);

	toggle_captioning(data);
	// Starting can fail (no key / no audio source), so follow the actual state
	obs_property_set_description(property, data->captioning ? "Stop Caption" : "Start Caption");
	return true;
}

// --- Enumerate audio sources ---
static bool enum_audio_sources(void *param, obs_source_t *source)
{
	auto *list = static_cast<obs_property_t *>(param);
	uint32_t flags = obs_source_get_output_flags(source);
	if (flags & OBS_SOURCE_AUDIO) {
		const char *name = obs_source_get_name(source);
		if (name && strlen(name) > 0)
			obs_property_list_add_string(list, name, name);
	}
	return true;
}

// --- Properties UI ---
static obs_properties_t *elevenlabs_caption_get_properties(void *private_data)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	obs_properties_t *props = obs_properties_create();

	// API Key
	obs_property_t *p_api =
		obs_properties_add_text(props, "api_key", "ElevenLabs API Key", OBS_TEXT_PASSWORD);
	obs_property_set_long_description(
		p_api,
		"Your ElevenLabs API key.\n"
		"Get one at https://elevenlabs.io → Profile → API Keys.\n"
		"The free tier includes a monthly Scribe v2 quota; paid plans unlock higher usage.");

	// Audio source selection
	obs_property_t *audio_list =
		obs_properties_add_list(props, "audio_source", "Audio Source", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(audio_list, "(Select audio source)", "");
	obs_enum_sources(enum_audio_sources, audio_list);
	obs_property_set_long_description(
		audio_list,
		"OBS audio source to transcribe (microphone, desktop audio, media source, etc.).\n"
		"The source must be active in your current scene collection.\n"
		"Audio is resampled to 48 kHz PCM16 and streamed to ElevenLabs over WebSocket.");

	// Language selection (57 languages supported, showing common ones)
	obs_property_t *lang =
		obs_properties_add_list(props, "language", "Language", OBS_COMBO_TYPE_LIST,
					OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(lang, "Korean", "ko");
	obs_property_list_add_string(lang, "English", "en");
	obs_property_list_add_string(lang, "Japanese", "ja");
	obs_property_list_add_string(lang, "Chinese", "zh");
	obs_property_list_add_string(lang, "Spanish", "es");
	obs_property_list_add_string(lang, "French", "fr");
	obs_property_list_add_string(lang, "German", "de");
	obs_property_list_add_string(lang, "Portuguese", "pt");
	obs_property_list_add_string(lang, "Russian", "ru");
	obs_property_set_long_description(
		lang,
		"Target language for transcription.\n"
		"ElevenLabs Scribe v2 supports 57 languages; the list above shows the most common.\n"
		"Setting the correct language improves accuracy significantly over auto-detection,\n"
		"especially for short utterances and CJK languages.");

	// VAD settings
	obs_property_t *p_vad_thresh = obs_properties_add_float_slider(
		props, "vad_threshold", "VAD Threshold", 0.1, 0.9, 0.1);
	obs_property_set_long_description(
		p_vad_thresh,
		"Voice Activity Detection sensitivity (0.1 = sensitive, 0.9 = strict).\n"
		"Lower values pick up quieter speech but may trigger on background noise.\n"
		"Higher values only detect clear, loud speech.\n"
		"\n"
		"Recommended:\n"
		"• 0.2-0.3: Quiet room, soft-spoken speakers\n"
		"• 0.4: General use (default)\n"
		"• 0.5-0.7: Noisy environment, streaming with background music");

	obs_property_t *p_vad_silence = obs_properties_add_float_slider(
		props, "vad_silence_secs", "Silence Duration (sec)", 0.3, 3.0, 0.1);
	obs_property_set_long_description(
		p_vad_silence,
		"Silence duration (seconds) before ElevenLabs commits a speech segment\n"
		"and clears the live partial transcript. Shorter values produce shorter\n"
		"caption segments; longer values keep text on screen and merge fragments.\n"
		"\n"
		"Recommended:\n"
		"• 0.3-0.5s: Continuous speech (sermons, lectures) — prevents screen overflow\n"
		"• 0.4s: General conversation (default)\n"
		"• 1.0-2.0s: Short Q&A or when you want fewer segment breaks\n"
		"• 2.0-3.0s: Long-form reading, want full sentences to stay visible");

	// --- Text Style ---

	// Font selection (system font dialog)
	obs_property_t *p_font = obs_properties_add_font(props, "font", "Font");
	obs_property_set_long_description(
		p_font,
		"System font picker for the caption text.\n"
		"For CJK languages, choose a font that includes the needed glyphs\n"
		"(e.g. Apple SD Gothic Neo on macOS, Malgun Gothic on Windows,\n"
		"Noto Sans CJK on Linux).");

	// Text colors
	obs_property_t *p_color1 = obs_properties_add_color(props, "color1", "Text Color");
	obs_property_set_long_description(p_color1, "Primary text color for captions.");

	obs_property_t *p_color2 =
		obs_properties_add_color(props, "color2", "Text Color 2 (Gradient)");
	obs_property_set_long_description(
		p_color2,
		"Secondary color used for a vertical gradient (macOS/Linux FreeType renderer only).\n"
		"Set to the same value as Text Color for a solid fill.\n"
		"Ignored on Windows (GDI+ renderer does not support gradients).");

	// Text effects
	obs_property_t *p_outline = obs_properties_add_bool(props, "outline", "Outline");
	obs_property_set_long_description(
		p_outline,
		"Draws a black outline around each glyph for readability over busy backgrounds.\n"
		"Strongly recommended for streaming over gameplay or video footage.");

	obs_property_t *p_shadow = obs_properties_add_bool(props, "drop_shadow", "Drop Shadow");
	obs_property_set_long_description(
		p_shadow,
		"Adds a drop shadow behind the text for extra contrast.\n"
		"Can be combined with Outline. Windows GDI+ renderer ignores this option.");

	// Text layout
	obs_property_t *p_width = obs_properties_add_int(
		props, "custom_width", "Custom Text Width (0=auto)", 0, 4096, 1);
	obs_property_set_long_description(
		p_width,
		"Maximum width of the text box in pixels (0 = auto-size to text).\n"
		"Set to your stream width (e.g. 1920) and enable Word Wrap to keep\n"
		"long captions from extending off-screen.");

	obs_property_t *p_wrap = obs_properties_add_bool(props, "word_wrap", "Word Wrap");
	obs_property_set_long_description(
		p_wrap,
		"Wraps long caption lines to the next row when they exceed Custom Text Width.\n"
		"Requires Custom Text Width > 0 to take effect.");

	// Buttons
	obs_properties_add_button(props, "test_connection", "Test Connection", on_test_clicked);

	const char *btn_text = (data && data->captioning) ? "Stop Caption" : "Start Caption";
	obs_properties_add_button(props, "start_stop", btn_text, on_start_stop_clicked);

	return props;
}

static void elevenlabs_caption_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "api_key", "");
	obs_data_set_default_string(settings, "language", "ko");
	obs_data_set_default_string(settings, "audio_source", "");
	obs_data_set_default_double(settings, "vad_threshold", 0.4);
	obs_data_set_default_double(settings, "vad_silence_secs", 0.4);

	// Font defaults (obs_data_t object)
	obs_data_t *font_obj = obs_data_create();
#if defined(_WIN32)
	obs_data_set_default_string(font_obj, "face", "Malgun Gothic");
#elif defined(__APPLE__)
	obs_data_set_default_string(font_obj, "face", "Apple SD Gothic Neo");
#else
	obs_data_set_default_string(font_obj, "face", "Noto Sans CJK KR");
#endif
	obs_data_set_default_string(font_obj, "style", "Regular");
	obs_data_set_default_int(font_obj, "size", 48);
	obs_data_set_default_int(font_obj, "flags", 0);
	obs_data_set_default_obj(settings, "font", font_obj);
	obs_data_release(font_obj);

	// Text style defaults
	obs_data_set_default_int(settings, "color1", 0xFFFFFFFF);
	obs_data_set_default_int(settings, "color2", 0xFFFFFFFF);
	obs_data_set_default_bool(settings, "outline", false);
	obs_data_set_default_bool(settings, "drop_shadow", false);
	obs_data_set_default_int(settings, "custom_width", 0);
	obs_data_set_default_bool(settings, "word_wrap", false);
}

static uint32_t elevenlabs_caption_get_width(void *private_data)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	return data->text_source ? obs_source_get_width(data->text_source) : 0;
}

static uint32_t elevenlabs_caption_get_height(void *private_data)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	return data->text_source ? obs_source_get_height(data->text_source) : 0;
}

static void elevenlabs_caption_video_render(void *private_data, gs_effect_t *)
{
	auto *data = static_cast<elevenlabs_caption_data *>(private_data);
	if (data->text_source)
		obs_source_video_render(data->text_source);
}

// --- Source registration ---
static obs_source_info elevenlabs_caption_source_info = {};

bool obs_module_load(void)
{
	elevenlabs_caption_source_info.id = "elevenlabs_caption";
	elevenlabs_caption_source_info.type = OBS_SOURCE_TYPE_INPUT;
	elevenlabs_caption_source_info.output_flags = OBS_SOURCE_VIDEO;
	elevenlabs_caption_source_info.get_name = elevenlabs_caption_get_name;
	elevenlabs_caption_source_info.create = elevenlabs_caption_create;
	elevenlabs_caption_source_info.destroy = elevenlabs_caption_destroy;
	elevenlabs_caption_source_info.update = elevenlabs_caption_update;
	elevenlabs_caption_source_info.get_properties = elevenlabs_caption_get_properties;
	elevenlabs_caption_source_info.get_defaults = elevenlabs_caption_get_defaults;
	elevenlabs_caption_source_info.get_width = elevenlabs_caption_get_width;
	elevenlabs_caption_source_info.get_height = elevenlabs_caption_get_height;
	elevenlabs_caption_source_info.video_render = elevenlabs_caption_video_render;

	obs_register_source(&elevenlabs_caption_source_info);

	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "plugin unloaded");
}
