/*
 * Headless regression tests: real libobs + the real plugin source + a local mock
 * of the ElevenLabs realtime server. No OBS window, no user settings, no API key.
 *
 * Usage: headless_test <scenario>      (see run.sh, which runs all of them)
 *        headless_test live <wav>      key in $ELEVENLABS_API_KEY, 48 kHz mono s16 WAV
 */
#ifndef PLUGIN_SOURCE
#define PLUGIN_SOURCE "../../src/plugin-main.cpp"
#endif
#include PLUGIN_SOURCE

#include <util/platform.h>
#include <ixwebsocket/IXWebSocketServer.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>

using namespace std::chrono_literals;
using clk = std::chrono::steady_clock;

static int failures = 0;
static void check(bool ok, const std::string &what)
{
	printf("  %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
	fflush(stdout);
	if (!ok)
		failures++;
}

static bool wait_for(const std::function<bool()> &pred, std::chrono::milliseconds limit)
{
	auto end = clk::now() + limit;
	while (clk::now() < end) {
		if (pred())
			return true;
		std::this_thread::sleep_for(20ms);
	}
	return pred();
}

// ─── Mock server ───
// Mimics the documented behaviour: energy VAD commits after 0.4 s of silence, and the
// connection is closed after 15 s without any client message.
struct mock_server {
	std::string mode; // normal | auth_error | rate_limited
	std::unique_ptr<ix::WebSocketServer> server;
	std::atomic<int> connections{0}, chunks{0}, commits{0}, bad_chunks{0}, idle_closes{0};
	std::atomic<int64_t> last_msg_ms{0};
	std::atomic<bool> quit{false};
	std::thread idle_thread;
	std::mutex m;
	int silent_samples{0}, utterance{0};
	bool speaking{false};

	static int64_t now_ms()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(clk::now().time_since_epoch()).count();
	}

	static std::vector<int16_t> decode(const std::string &in)
	{
		std::string bytes;
		uint32_t acc = 0;
		int bits = 0;
		for (char c : in) {
			const char *p = c == '=' ? nullptr : strchr(b64_table, c);
			if (!p)
				break;
			acc = (acc << 6) | (uint32_t)(p - b64_table);
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				bytes.push_back((char)((acc >> bits) & 0xFF));
			}
		}
		std::vector<int16_t> pcm(bytes.size() / 2);
		memcpy(pcm.data(), bytes.data(), pcm.size() * 2);
		return pcm;
	}

	void on_audio(ix::WebSocket &ws, const std::string &str)
	{
		last_msg_ms = now_ms();
		json j = json::parse(str);
		if (j.value("message_type", "") != "input_audio_chunk" || j.value("sample_rate", 0) != 48000) {
			bad_chunks++;
			return;
		}
		chunks++;
		std::vector<int16_t> pcm = decode(j["audio_base_64"]);
		int peak = 0;
		for (int16_t s : pcm)
			peak = std::max(peak, std::abs((int)s));

		std::lock_guard<std::mutex> lock(m);
		if (peak > 500) {
			silent_samples = 0;
			if (!speaking) {
				speaking = true;
				utterance++;
				ws.send(json{{"message_type", "partial_transcript"},
					     {"text", "utt" + std::to_string(utterance)}}
						.dump());
			}
		} else if (speaking) {
			silent_samples += (int)pcm.size();
			if (silent_samples >= 48000 * 4 / 10) {
				speaking = false;
				commits++;
				ws.send(json{{"message_type", "committed_transcript"},
					     {"text", "utt" + std::to_string(utterance) + "."}}
						.dump());
			}
		}
	}

	bool start(int port, const std::string &m_)
	{
		mode = m_;
		server = std::make_unique<ix::WebSocketServer>(port, "127.0.0.1");
		server->setOnClientMessageCallback([this](std::shared_ptr<ix::ConnectionState>, ix::WebSocket &ws,
							  const ix::WebSocketMessagePtr &msg) {
			if (msg->type == ix::WebSocketMessageType::Open) {
				connections++;
				last_msg_ms = now_ms();
				if (mode == "normal") {
					ws.send(R"({"message_type":"session_started","session_id":"mock"})");
				} else {
					ws.send(json{{"message_type", mode}, {"error", "mock " + mode}}.dump());
					ws.close(1008, mode);
				}
			} else if (msg->type == ix::WebSocketMessageType::Message && mode == "normal") {
				on_audio(ws, msg->str);
			}
		});
		if (!server->listen().first)
			return false;
		server->start();
		idle_thread = std::thread([this] {
			while (!quit) {
				std::this_thread::sleep_for(100ms);
				if (now_ms() - last_msg_ms > 15000)
					for (auto &c : server->getClients()) {
						idle_closes++;
						last_msg_ms = now_ms();
						c->close(1000, "idle");
					}
			}
		});
		return true;
	}

	~mock_server()
	{
		quit = true;
		if (idle_thread.joinable())
			idle_thread.join();
		if (server)
			server->stop();
	}
};

// ─── OBS side ───
static const char *feed_name(void *)
{
	return "feed";
}
static void *feed_create(obs_data_t *, obs_source_t *s)
{
	return s;
}
static void feed_destroy(void *) {}

// Pushes 48 kHz mono audio in real time, like a microphone
struct feeder {
	obs_source_t *src;
	std::atomic<bool> loud{false}, quit{false};
	std::thread th;
	explicit feeder(obs_source_t *s) : src(s)
	{
		th = std::thread([this] {
			auto next = clk::now();
			std::vector<float> buf(1024);
			double phase = 0;
			while (!quit) {
				for (float &f : buf) {
					phase += 0.05;
					f = loud ? (float)(0.3 * std::sin(phase)) : 0.0f;
				}
				push(buf.data(), 1024);
				next += std::chrono::microseconds(21333);
				std::this_thread::sleep_until(next);
			}
		});
	}
	void push(const float *p, uint32_t frames)
	{
		struct obs_source_audio a = {};
		a.data[0] = reinterpret_cast<const uint8_t *>(p);
		a.frames = frames;
		a.speakers = SPEAKERS_MONO;
		a.format = AUDIO_FORMAT_FLOAT;
		a.samples_per_sec = 48000;
		a.timestamp = os_gettime_ns();
		obs_source_output_audio(src, &a);
	}
	void stop()
	{
		quit = true;
		if (th.joinable())
			th.join();
	}
	~feeder() { stop(); }
};

static obs_data_t *caption_settings_data()
{
	obs_data_t *out = nullptr;
	obs_enum_all_sources(
		[](void *p, obs_source_t *s) {
			const char *n = obs_source_get_name(s);
			if (n && strcmp(n, "elevenlabs_text") == 0) {
				*static_cast<obs_data_t **>(p) = obs_source_get_settings(s);
				return false;
			}
			return true;
		},
		&out);
	return out;
}
static std::string caption()
{
	obs_data_t *d = caption_settings_data();
	std::string s = d ? obs_data_get_string(d, "text") : "";
	obs_data_release(d);
	return s;
}
static long long caption_int(const char *key)
{
	obs_data_t *d = caption_settings_data();
	long long v = d ? obs_data_get_int(d, key) : -1;
	obs_data_release(d);
	return v;
}

static obs_source_t *make_caption(const char *key = "mock-key")
{
	obs_data_t *s = obs_data_create();
	obs_data_set_string(s, "api_key", key);
	obs_data_set_string(s, "audio_source", "mic");
	obs_data_set_string(s, "language", "ko");
	obs_source_t *src = obs_source_create("elevenlabs_caption", "cap", s, nullptr);
	obs_data_release(s);
	return src;
}
static void press(obs_source_t *src, const char *button)
{
	obs_properties_t *props = obs_source_properties(src);
	obs_property_button_clicked(obs_properties_get(props, button), src);
	obs_properties_destroy(props);
}

int main(int argc, char **argv)
{
	std::string sc = argc > 1 ? argv[1] : "";
	setvbuf(stdout, nullptr, _IOLBF, 0);
	base_set_log_handler(
		[](int, const char *fmt, va_list ap, void *) {
			char line[2048];
			vsnprintf(line, sizeof line, fmt, ap);
			if (strstr(line, "elevenlabs") || getenv("VERBOSE"))
				fprintf(stderr, "    | %s\n", line);
		},
		nullptr);

	if (!obs_startup("en-US", nullptr, nullptr))
		return 2;
	struct obs_audio_info oai = {48000, SPEAKERS_STEREO};
	if (!obs_reset_audio(&oai))
		return 2;
	static obs_source_info feed = {};
	feed.id = "feed";
	feed.type = OBS_SOURCE_TYPE_INPUT;
	feed.output_flags = OBS_SOURCE_AUDIO;
	feed.get_name = feed_name;
	feed.create = feed_create;
	feed.destroy = feed_destroy;
	obs_register_source(&feed);
	obs_module_load();

	printf("== %s\n", sc.c_str());
	{
		mock_server srv;
		std::string mode = "normal";
		if (sc == "bad_key" || sc == "test_bad_key")
			mode = "auth_error";
		if (sc == "rate_limited")
			mode = "rate_limited";
		int port = getenv("MOCK_PORT") ? atoi(getenv("MOCK_PORT")) : 0;
		if (sc != "live" && !srv.start(port, mode)) {
			printf("cannot listen on port %d\n", port);
			return 2;
		}

		obs_source_t *mic = obs_source_create("feed", "mic", nullptr, nullptr);
		feeder fd(mic);

		if (sc == "speech") {
			obs_source_t *cap = make_caption();
			press(cap, "start_stop");
			check(wait_for([] { return caption() == "Listening..."; }, 5s), "session starts");
			fd.loud = true;
			check(wait_for([] { return caption() == "utt1"; }, 3s), "partial shown");
			fd.loud = false;
			check(wait_for([] { return caption() == "utt1."; }, 3s), "commit shown");
			fd.loud = true;
			wait_for([] { return caption().find("utt2") != std::string::npos; }, 3s);
			check(caption() == "utt1. utt2", "next partial separated by a space (got '" + caption() + "')");
			// Style edits must reach the caption already on screen
			obs_data_t *s = obs_data_create();
			obs_data_set_int(s, "color1", 0xFF00FF00);
			obs_source_update(cap, s);
			obs_data_release(s);
			auto *d = static_cast<elevenlabs_caption_data *>(obs_obj_get_data(cap));
			obs_data_t *cur = obs_source_get_settings(cap);
			elevenlabs_caption_update(d, cur); // no render thread here to run the deferred update
			obs_data_release(cur);
			check(caption_int("color1") == 0xFF00FF00 && caption() == "utt1. utt2",
			      "colour change applies immediately while captioning");
			int c0 = srv.chunks;
			std::this_thread::sleep_for(3s);
			int rate = (srv.chunks - c0) / 3;
			check(rate <= 12, "audio batched into >=0.1 s chunks (" + std::to_string(rate) + "/s)");
			check(srv.bad_chunks == 0, "all chunks well-formed");
			press(cap, "start_stop");
			obs_source_release(cap);
		} else if (sc == "mute" || sc == "source_stops") {
			obs_source_t *cap = make_caption();
			press(cap, "start_stop");
			wait_for([] { return caption() == "Listening..."; }, 5s);
			fd.loud = true;
			wait_for([] { return caption() == "utt1"; }, 3s);
			if (sc == "mute")
				obs_source_set_muted(mic, true);
			else
				fd.stop();
			check(wait_for([&] { return srv.commits == 1; }, 4s), "sentence is finalised after audio stops");
			std::this_thread::sleep_for(20s);
			check(srv.idle_closes == 0 && srv.connections == 1,
			      "connection survives 20 s without audio (connections=" +
				      std::to_string(srv.connections) + ")");
			if (sc == "mute") {
				obs_source_set_muted(mic, false);
				check(wait_for([] { return caption().find("utt2") != std::string::npos; }, 3s),
				      "captions resume after unmute");
			}
			press(cap, "start_stop");
			obs_source_release(cap);
		} else if (sc == "bad_key" || sc == "rate_limited") {
			obs_source_t *cap = make_caption();
			press(cap, "start_stop");
			std::this_thread::sleep_for(8s);
			int n = srv.connections;
			if (sc == "bad_key") {
				check(n == 1, "no reconnect with a rejected key (connections=" + std::to_string(n) + ")");
				check(caption() == "Error: mock auth_error", "error stays visible ('" + caption() + "')");
			} else {
				check(n >= 2 && n <= 3,
				      "transient error retries with backoff (connections=" + std::to_string(n) + ")");
			}
			auto t = clk::now();
			press(cap, "start_stop");
			check(clk::now() - t < 2s, "Stop does not hang while waiting to reconnect");
			obs_source_release(cap);
		} else if (sc == "test_ok" || sc == "test_bad_key") {
			obs_source_t *cap = make_caption();
			press(cap, "test_connection");
			std::this_thread::sleep_for(3s);
			std::string t = caption();
			if (sc == "test_ok")
				check(t.find("Connected OK") == 0, "result stays readable ('" + t + "')");
			else
				check(t == "Error: mock auth_error", "rejected key is reported ('" + t + "')");
			check(srv.server->getClients().empty(), "test connection is closed");
			obs_source_release(cap);
		} else if (sc == "test_while_captioning") {
			obs_source_t *cap = make_caption();
			press(cap, "start_stop");
			wait_for([] { return caption() == "Listening..."; }, 5s);
			fd.loud = true;
			for (int i = 0; i < 10; i++) {
				press(cap, "test_connection");
				std::this_thread::sleep_for(100ms);
			}
			fd.loud = false;
			check(wait_for([&] { return srv.commits >= 1; }, 5s) && srv.connections == 1,
			      "live session untouched (connections=" + std::to_string(srv.connections) + ")");
			press(cap, "start_stop");
			obs_source_release(cap);
		} else if (sc == "destroy_during_test") {
			for (int i = 0; i < 40; i++) {
				obs_source_t *cap = make_caption();
				press(cap, "test_connection");
				if (i % 2)
					press(cap, "test_connection");
				std::this_thread::sleep_for(std::chrono::milliseconds(i % 8));
				obs_source_release(cap);
			}
			check(true, "no crash");
		} else if (sc == "toggle_stress") {
			// Hotkey thread, UI thread and settings edits at once
			obs_source_t *cap = make_caption();
			auto *d = static_cast<elevenlabs_caption_data *>(obs_obj_get_data(cap));
			fd.loud = true;
			std::atomic<bool> quit{false};
			std::thread hot([&] {
				while (!quit) {
					hotkey_toggle_caption(d, 0, nullptr, true);
					std::this_thread::sleep_for(7ms);
				}
			});
			std::thread upd([&] {
				int i = 0;
				while (!quit) {
					obs_data_t *s = obs_source_get_settings(cap);
					obs_data_set_string(s, "language", i++ % 2 ? "ko" : "a-much-longer-language-code");
					elevenlabs_caption_update(d, s);
					obs_data_release(s);
				}
			});
			for (int i = 0; i < 60; i++) {
				press(cap, i % 3 ? "start_stop" : "test_connection");
				std::this_thread::sleep_for(11ms);
			}
			quit = true;
			hot.join();
			upd.join();
			obs_source_release(cap);
			check(true, "no crash");
		} else if (sc == "live") {
			const char *key = getenv("ELEVENLABS_API_KEY");
			std::ifstream f(argc > 2 ? argv[2] : "", std::ios::binary);
			std::string w((std::istreambuf_iterator<char>(f)), {});
			fd.stop();
			obs_source_t *cap = make_caption(key ? key : "invalid");
			press(cap, "test_connection");
			std::this_thread::sleep_for(4s);
			printf("  test connection: '%s'\n", caption().c_str());
			press(cap, "start_stop");
			std::string last;
			auto show = [&] {
				std::string c = caption();
				if (c != last)
					printf("  caption: %s\n", (last = c).c_str());
			};
			auto idle = [&](std::chrono::milliseconds d) {
				auto end = clk::now() + d;
				while (clk::now() < end) {
					show();
					std::this_thread::sleep_for(50ms);
				}
			};
			idle(3s);
			auto play = [&] {
				size_t pos = w.find("data");
				if (pos == std::string::npos)
					return;
				auto next = clk::now();
				std::vector<float> b(1024);
				for (pos += 8; pos + 2048 <= w.size(); pos += 2048) {
					for (int i = 0; i < 1024; i++) {
						int16_t v;
						memcpy(&v, &w[pos + i * 2], 2);
						b[i] = v / 32768.0f;
					}
					fd.push(b.data(), 1024);
					show();
					next += std::chrono::microseconds(21333);
					std::this_thread::sleep_until(next);
				}
			};
			play();
			printf("  -- audio stopped abruptly; 20 s without audio --\n");
			idle(20s);
			play();
			idle(3s);
			press(cap, "start_stop");
			obs_source_release(cap);
		} else {
			printf("unknown scenario\n");
			return 2;
		}

		fd.stop();
		obs_source_release(mic);
	}
	obs_shutdown();
	printf(failures ? "-- %s: %d FAILED\n" : "-- %s: passed\n", sc.c_str(), failures);
	return failures ? 1 : 0;
}
