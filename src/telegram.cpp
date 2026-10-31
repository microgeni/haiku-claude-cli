#include "telegram.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "api.h"
#include "commands.h"
#include "models.h"
#include "tee_sink.h"
#include "telegram_text.h"
#include "tools.h"
#include "tui.h"

namespace telegram {

using json = nlohmann::json;

// ── TelegramSink ────────────────────────────────────────────────────────────

int64_t TelegramSink::NowMs() {
	using namespace std::chrono;
	return duration_cast<milliseconds>(
		steady_clock::now().time_since_epoch()).count();
}

TelegramSink::TelegramSink(Client& client, int64_t chatId,
                            bool allowDestructive,
                            std::unordered_set<std::string>& allowedSet,
                            PermQueue& permQueue)
	: fClient(client)
	, fChatId(chatId)
	, fAllowDestructive(allowDestructive)
	, fAllowedSet(allowedSet)
	, fPermQueue(permQueue)
{
}

int64_t TelegramSink::SentPlaceholder(const std::string& text) {
	return fClient.SendMessageWithId(fChatId, text);
}

// Build the full display text: assistant text followed by any
// collapsed tool cards.
std::string TelegramSink::BuildDisplayText() const {
	std::string out = fBuffer;
	for (const auto& card : fToolCards) {
		if (!card.started) continue;
		if (!out.empty() && out.back() != '\n') out += '\n';
		if (!card.finished) {
			// Tool still running.
			out += "\xF0\x9F\x94\xA7 " + card.name  // 🔧
			    + ": " + card.summary + "\xE2\x80\xA6"; // …
		} else {
			out += (card.ok ? "\xE2\x9C\x85" : "\xE2\x9C\x8B") // ✅ / ✋
			    + std::string(" ") + card.name + " "
			    + (card.ok ? "\xE2\x9C\x93" : "\xE2\x9C\x97"); // ✓ / ✗
		}
	}
	return out;
}

bool TelegramSink::EditCurrent(bool final) {
	if (fCurrentMsgId == 0) return false;
	const int64_t now = NowMs();
	if (!final && (now - fLastEditMs) < kEditThrottleMs) return true; // throttled
	const std::string text = BuildDisplayText();
	const std::string display = (!final && fInMessage)
		? text + " \xE2\x96\x8C"   // append streaming cursor ▌
		: text;
	const bool ok = fClient.EditMessageText(fChatId, fCurrentMsgId, display);
	if (ok) fLastEditMs = now;
	return ok;
}

// ── StructuredSink methods ───────────────────────────────────────────────────

void TelegramSink::BeginMessage(const std::string& /*role*/) {
	fBuffer.clear();
	fToolCards.clear();
	fInMessage = true;
	fCurrentMsgId = SentPlaceholder("\xE2\x8F\xB3 thinking\xE2\x80\xA6"); // ⏳ thinking…
	fLastEditMs   = NowMs();
}

void TelegramSink::AppendText(const std::string& chunk) {
	if (!fInMessage) return;
	fBuffer += chunk;
	EditCurrent(/*final=*/false);
}

void TelegramSink::EndMessage() {
	if (!fInMessage) return;
	fInMessage = false;
	// Before the final edit, not after: the reply is about to become
	// visible, and a refresh racing in behind it would re-assert "typing"
	// over a message that is already complete.
	StopTyping();
	EditCurrent(/*final=*/true);
	fCurrentMsgId = 0;
}

void TelegramSink::ToolStarted(const std::string& name,
                                const std::string& summary) {
	ToolCard card;
	card.name    = name;
	card.summary = summary;
	card.started = true;
	fToolCards.push_back(std::move(card));
	EditCurrent(/*final=*/false); // show "🔧 bash: …" immediately
}

void TelegramSink::ToolFinished(const std::string& name,
                                 bool ok,
                                 const std::string& detail) {
	for (auto& card : fToolCards) {
		if (card.name == name && card.started && !card.finished) {
			card.finished = true;
			card.ok       = ok;
			(void)detail; // stored implicitly; not displayed by default
			break;
		}
	}
	EditCurrent(/*final=*/false); // update ✅ / ✋
}

int TelegramSink::AskChoice(const std::string& prompt,
                             const std::vector<std::string>& options) {
	if (options.empty()) return -1;

	// Build an inline keyboard — one button per option.
	std::vector<std::vector<Button>> kb;
	for (size_t i = 0; i < options.size(); ++i) {
		Button b;
		b.text          = std::to_string(i + 1) + ". " + options[i];
		b.callback_data = "choice:" + std::to_string(i);
		kb.push_back({ std::move(b) });
	}
	const int64_t msg_id = fClient.SendMessageWithId(fChatId, prompt, kb);
	if (msg_id == 0) return -1;

	// Block waiting for a callback tap.
	std::unique_lock<std::mutex> lk(fPermQueue.mu);
	fPermQueue.cv.wait_for(lk, std::chrono::seconds(120),
		[&]{ return !fPermQueue.callbacks.empty(); });
	if (fPermQueue.callbacks.empty()) return -1;
	const std::string cb = fPermQueue.callbacks.front();
	fPermQueue.callbacks.pop_front();
	lk.unlock();

	if (cb.rfind("choice:", 0) == 0) {
		try { return std::stoi(cb.substr(7)); } catch (...) {}
	}
	return -1;
}

sink::Permission TelegramSink::AskPermission(const std::string& tool,
                                              const std::string& preview) {
	// Already session-approved.
	if (fAllowedSet.count(tool)) return sink::Permission::kAllow;

	// Non-interactive mode with blanket allow.
	if (fAllowDestructive) return sink::Permission::kAllow;

	// Send an inline-keyboard permission prompt.
	const std::string question =
		"\xF0\x9F\x94\x90 Allow " + tool + "?\n\n" + preview; // 🔐
	const std::vector<std::vector<Button>> kb = {
		{{ "✅ Yes, once",            "perm:yes"    }},
		{{ "🔓 Yes, always this session", "perm:always" }},
		{{ "🚫 No, deny",             "perm:no"     }},
	};
	const int64_t msg_id = fClient.SendMessageWithId(fChatId, question, kb);

	// Block waiting for a perm:* callback tap.
	std::unique_lock<std::mutex> lk(fPermQueue.mu);
	fPermQueue.cv.wait_for(lk, std::chrono::seconds(120),
		[&]{ return !fPermQueue.callbacks.empty() || g_interrupted != 0; });

	if (fPermQueue.callbacks.empty() || g_interrupted) {
		if (msg_id)
			fClient.EditMessageText(fChatId, msg_id,
				"\xF0\x9F\x94\x90 " + tool + " \xE2\x86\x92 \xF0\x9F\x9A\xAB timed out / cancelled");
		return sink::Permission::kDeny;
	}
	const std::string cb = fPermQueue.callbacks.front();
	fPermQueue.callbacks.pop_front();
	lk.unlock();

	if (cb == "perm:always") {
		fAllowedSet.insert(tool);
		if (msg_id)
			fClient.EditMessageText(fChatId, msg_id,
				"\xF0\x9F\x94\x90 " + tool + " \xE2\x86\x92 \xE2\x9C\x85 always allowed this session");
		return sink::Permission::kAllowAlways;
	}
	if (cb == "perm:yes") {
		if (msg_id)
			fClient.EditMessageText(fChatId, msg_id,
				"\xF0\x9F\x94\x90 " + tool + " \xE2\x86\x92 \xE2\x9C\x85 allowed once");
		return sink::Permission::kAllow;
	}
	// perm:no or anything else.
	if (msg_id)
		fClient.EditMessageText(fChatId, msg_id,
			"\xF0\x9F\x94\x90 " + tool + " \xE2\x86\x92 \xF0\x9F\x9A\xAB denied");
	return sink::Permission::kDeny;
}

void TelegramSink::SetStatus(sink::StatusKind kind) {
	// Arms (or disarms) the typing keepalive — never a persistent message.
	if (kind == sink::StatusKind::kIdle) {
		StopTyping();
		return;
	}
	StartTyping();
}

// Begin refreshing the typing indicator, if it is not already running.
// The first action is sent by the worker immediately rather than here, so
// that arming the keepalive costs the turn thread nothing but a spawn.
void TelegramSink::StartTyping() {
	if (fTypingRun.exchange(true)) return; // already armed
	fTypingThread = std::thread([this] {
		while (fTypingRun.load()) {
			fClient.SendChatAction(fChatId, "typing");
			// Wait on the condition variable rather than sleeping, so a
			// stop lands within microseconds instead of up to four seconds
			// — the difference between a tidy handover to the finished
			// reply and a stale "typing" flickering on after it.
			std::unique_lock<std::mutex> lk(fTypingMu);
			fTypingCv.wait_for(lk, std::chrono::seconds(kTypingRefreshSec),
				[this] { return !fTypingRun.load(); });
		}
	});
}

// Stop and join the keepalive. Idempotent: the exchange means only the
// first of several calls (kIdle, then EndMessage, then the destructor)
// does the work, and the rest are no-ops.
void TelegramSink::StopTyping() {
	if (!fTypingRun.exchange(false)) return; // not armed
	fTypingCv.notify_all();
	if (fTypingThread.joinable()) fTypingThread.join();
}

// The keepalive thread borrows `this`, so it must be stopped before any
// member it touches is destroyed — not left to chance on an error path.
TelegramSink::~TelegramSink() {
	StopTyping();
}

void TelegramSink::OnError(const std::string& message) {
	const std::string text = "\xE2\x9D\x8C Error: " + message; // ❌
	if (fCurrentMsgId != 0) {
		fClient.EditMessageText(fChatId, fCurrentMsgId, text);
		fCurrentMsgId = 0;
		fInMessage    = false;
	} else {
		fClient.SendMessage(fChatId, text);
	}
}

// ── OutputSink adapter methods (removed when SendWithTools takes StructuredSink*) ──

void TelegramSink::OnText(const std::string& chunk) {
	AppendText(chunk);
}

void TelegramSink::OnToolStatus(const std::string& phase) {
	if (phase.empty()) {
		// Tool finished — find the last unfinished card and mark it done.
		for (auto it = fToolCards.rbegin(); it != fToolCards.rend(); ++it) {
			if (it->started && !it->finished) {
				it->finished = true;
				it->ok       = true;
				break;
			}
		}
		EditCurrent(/*final=*/false);
	} else {
		// Tool started. Extract name (and optional ": args") from the
		// "🔧 running <Name>: <args>…" format produced by SendWithTools.
		const std::string prefix = " running ";
		std::string name = phase;
		std::string args;
		const auto p = phase.find(prefix);
		if (p != std::string::npos) {
			name = phase.substr(p + prefix.size());
			// Strip the trailing UTF-8 ellipsis (… == \xE2\x80\xA6) exactly,
			// so a command ending in a multibyte char isn't corrupted.
			const std::string kEllipsis = "\xE2\x80\xA6";
			if (name.size() >= kEllipsis.size()
			    && name.compare(name.size() - kEllipsis.size(),
			                    kEllipsis.size(), kEllipsis) == 0)
				name.resize(name.size() - kEllipsis.size());
			const auto colon = name.find(": ");
			if (colon != std::string::npos) {
				args = name.substr(colon + 2);
				name.resize(colon);
			}
		}
		ToolStarted(name, args.empty() ? "running" : args);
	}
}

api::Permission TelegramSink::AskPermission(const std::string& tool,
                                             const nlohmann::json& input,
                                             std::string* denial_reason) {
	// Build a brief preview from the tool input.
	std::string preview;
	if (input.contains("command") && input["command"].is_string())
		preview = input["command"].get<std::string>();
	else
		preview = input.dump(-1, ' ', false,
		    nlohmann::json::error_handler_t::replace).substr(0, 200);

	const sink::Permission p = AskPermission(tool, preview);
	switch (p) {
		case sink::Permission::kAllow:
		case sink::Permission::kAllowAlways:
			return api::Permission::Allow;
		case sink::Permission::kDeny:
			if (denial_reason)
				*denial_reason = "user denied permission via Telegram";
			return api::Permission::Deny;
	}
	return api::Permission::Deny;
}

namespace {

size_t append_cb(void* ptr, size_t size, size_t nmemb, void* userp) {
	auto* out = static_cast<std::string*>(userp);
	out->append(static_cast<char*>(ptr), size * nmemb);
	return size * nmemb;
}

// curl progress / transfer callback used to abort an in-flight
// long-poll when the caller flips its keep_running flag to false.
// curl invokes it roughly once per second; returning non-zero
// causes curl_easy_perform to fail with CURLE_ABORTED_BY_CALLBACK.
int cancel_cb(void* clientp,
			  curl_off_t /*dltotal*/, curl_off_t /*dlnow*/,
			  curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
	auto* flag = static_cast<std::atomic<bool>*>(clientp);
	return (flag && !flag->load()) ? 1 : 0;
}

// How many times a 429 is waited out before PostJson gives up. Telegram's
// own retry_after is honoured, so this bounds the number of waits, not
// their length.
constexpr int kMaxFloodRetries = 3;

// Upper bound on a single honoured retry_after. Telegram normally asks for
// a few seconds; a pathological or hostile value must not park a streaming
// turn for minutes, so anything larger is treated as "give up" rather than
// silently clamped — a caller that waited 30s and still failed should see
// the failure, not a message delivered long after it was relevant.
constexpr long kMaxRetryAfterSec = 30;

// Seconds Telegram asked us to wait, from `parameters.retry_after` of a 429
// body. Returns -1 when the value is absent, unparseable or out of range:
// the caller then fails rather than guessing an interval, since a wrong
// guess means either hammering a flood-limited endpoint or stalling.
long flood_retry_after(const std::string& response) {
	try {
		const json j = json::parse(response);
		const auto params = j.find("parameters");
		if (params == j.end() || !params->is_object()) return -1;
		const auto ra = params->find("retry_after");
		if (ra == params->end() || !ra->is_number_integer()) return -1;
		const long secs = ra->get<long>();
		if (secs < 0 || secs > kMaxRetryAfterSec) return -1;
		return secs;
	} catch (const std::exception&) {
		return -1;
	}
}

// Sleep `secs` in short slices, bailing out early if the caller's
// keep_running flag drops. Returns false when the wait was cut short, so a
// cancelled long-poll does not go on to burn a retry. A zero retry_after
// (Telegram does send it) still yields one slice, which is what keeps a
// retry storm from becoming a busy loop.
bool interruptible_wait(long secs, std::atomic<bool>* keep_running) {
	using namespace std::chrono;
	const auto deadline = steady_clock::now() + seconds(secs);
	do {
		if (keep_running && !keep_running->load()) return false;
		std::this_thread::sleep_for(milliseconds(200));
	} while (steady_clock::now() < deadline);
	return true;
}

// ── Message splitting ───────────────────────────────────────────────────
// The UTF-8 / length / code-fence rules live in telegram_text.{h,cpp} so
// they can be unit tested without linking the network client. See that
// header for the reasoning.

} // namespace

Client::Client(std::string bot_token) : fToken(std::move(bot_token)) {}

std::string Client::ApiUrl(const std::string& method) const {
	return "https://api.telegram.org/bot" + fToken + "/" + method;
}

bool Client::PostJson(const std::string& method, const std::string& body,
					   std::string* out_response, long timeout_sec,
					   std::atomic<bool>* keep_running) {
	std::string sink;
	if (!out_response) out_response = &sink;

	// Telegram answers a flood with HTTP 429 and `parameters.retry_after`.
	// This used to fall into the generic non-2xx branch below and return
	// false, which every caller reports as a send failure — so a rate-limited
	// chunk of a streamed reply was simply dropped, with the user seeing
	// output stop mid-sentence. We live-edit a message as tokens arrive and
	// Telegram caps edits at roughly one per second, so 429 is an expected
	// operating condition here, not an error. Waiting it out is the only
	// response that preserves the message.
	for (int attempt = 0;; ++attempt) {
		// append_cb appends, so a retry that reused the buffer would hand the
		// caller two concatenated JSON documents and fail to parse.
		out_response->clear();

		CURL* curl = curl_easy_init();
		if (!curl) return false;

		curl_slist* headers = nullptr;
		headers = curl_slist_append(headers, "content-type: application/json");

		curl_easy_setopt(curl, CURLOPT_URL, ApiUrl(method).c_str());
		curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
		curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
		curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
		curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append_cb);
		curl_easy_setopt(curl, CURLOPT_WRITEDATA, out_response);
		curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_sec);
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl, CURLOPT_USERAGENT, "haiku-claude-cli");

		if (keep_running) {
			curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
			curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancel_cb);
			curl_easy_setopt(curl, CURLOPT_XFERINFODATA, keep_running);
		}

		const CURLcode res = curl_easy_perform(curl);
		long http_code = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
		curl_slist_free_all(headers);
		curl_easy_cleanup(curl);

		if (res != CURLE_OK) return false;

		if (http_code == 429 && attempt < kMaxFloodRetries) {
			const long wait = flood_retry_after(*out_response);
			// No usable retry_after: fail rather than invent an interval.
			if (wait < 0) return false;
			config::LogLine("telegram " + method + ": 429, waiting "
				+ std::to_string(wait) + "s (attempt "
				+ std::to_string(attempt + 1) + "/"
				+ std::to_string(kMaxFloodRetries) + ")");
			if (!interruptible_wait(wait, keep_running)) return false;
			continue;
		}

		if (http_code < 200 || http_code >= 300) return false;
		return true;
	}
}

// Synchronous getMe health check. Returns true and the bot is reachable
// and the token valid; otherwise sets *reason. Note: getMe does NOT detect
// a getUpdates Conflict (another poller) — that only shows up on the first
// getUpdates call, which the poll loop now logs.
bool Client::Preflight(std::string* reason) {
	if (fToken.empty()) {
		if (reason) *reason = "no bot_token configured";
		return false;
	}
	std::string response;
	if (!PostJson("getMe", json::object().dump(), &response, 15)) {
		if (reason) *reason = "network error contacting api.telegram.org";
		return false;
	}
	try {
		const json j = json::parse(response);
		if (!j.value("ok", false)) {
			if (reason)
				*reason = "Telegram rejected the token: "
					+ j.value("description", std::string("unknown error"));
			return false;
		}
	} catch (const std::exception& e) {
		if (reason) *reason = std::string("bad response from Telegram: ") + e.what();
		return false;
	}
	return true;
}

// One short getUpdates probe to detect the 409 Conflict that getMe cannot
// see. timeout=0 makes Telegram return immediately. Does not advance the
// offset meaningfully (a fresh poll loop will re-fetch). Returns true when
// polling is available.
bool Client::CheckPollAvailable(std::string* reason) {
	const json body = {
		{"offset",          fNextOffset},
		{"timeout",         0},
		{"allowed_updates", json::array({"message", "callback_query"})},
	};
	std::string response;
	if (!PostJson("getUpdates", body.dump(), &response, 15)) {
		if (reason) *reason = "network error contacting api.telegram.org";
		return false;
	}
	try {
		const json j = json::parse(response);
		if (!j.value("ok", false)) {
			const std::string desc = j.value("description", std::string{});
			if (desc.find("Conflict") != std::string::npos) {
				if (reason)
					*reason = "another bot instance is already polling this "
						"token (close any other Claude session or app using the "
						"same Telegram bot, then try again)";
			} else if (reason) {
				*reason = desc.empty() ? "getUpdates failed" : desc;
			}
			return false;
		}
	} catch (const std::exception& e) {
		if (reason) *reason = std::string("bad response from Telegram: ") + e.what();
		return false;
	}
	return true;
}

std::vector<Update> Client::poll(int timeout_sec, std::atomic<bool>* keep_running,
								 bool* out_error) {
	// Assume failure until we successfully parse an ok response; every
	// early-return below is a failure the caller should back off on.
	if (out_error) *out_error = true;

	const json body = {
		{"offset",          fNextOffset},
		{"timeout",         timeout_sec},
		{"allowed_updates", json::array({"message", "callback_query"})},
	};

	std::string response;
	if (!PostJson("getUpdates", body.dump(), &response,
				   static_cast<long>(timeout_sec + 10),
				   keep_running)) {
		// A caller-requested cancel (keep_running flipped) trips the curl
		// progress callback and looks like a transport failure, but it is
		// an orderly shutdown, not an error to back off on.
		if (keep_running && !keep_running->load() && out_error)
			*out_error = false;
		return {};
	}

	std::vector<Update> out;
	try {
		const json j = json::parse(response);
		if (!j.value("ok", false)) {
			// Surface Telegram's error so failures aren't silent. The most
			// common one is HTTP 409 "Conflict: terminated by other
			// getUpdates request" — another bot instance (a CLI session or a
			// second app) is already long-polling the same token. Only one
			// getUpdates consumer per bot is allowed.
			const std::string desc = j.value("description", std::string{});
			config::LogLine("telegram getUpdates not ok: "
				+ (desc.empty() ? response.substr(0, 200) : desc));
			return out;
		}
		if (!j.contains("result") || !j["result"].is_array()) return out;

		// Got a well-formed ok response. Even if it carries zero updates
		// (a plain long-poll timeout), the call succeeded — clear the
		// error flag so the loop does not back off on quiet periods.
		if (out_error) *out_error = false;

		for (const auto& entry : j["result"]) {
			const int64_t id = entry.value("update_id", int64_t{0});
			if (id >= fNextOffset) fNextOffset = id + 1;

			// Button tap from a previous inline keyboard.
			if (entry.contains("callback_query")) {
				const auto& cb = entry["callback_query"];
				Update u;
				u.update_id        = id;
				u.is_callback      = true;
				u.callback_query_id = cb.value("id", std::string{});
				u.text             = cb.value("data", std::string{});
				if (cb.contains("from")) {
					u.user_id  = cb["from"].value("id", int64_t{0});
					u.username = cb["from"].value("username", std::string{});
				}
				if (cb.contains("message") && cb["message"].contains("chat")) {
					u.chat_id = cb["message"]["chat"].value("id", int64_t{0});
				}
				out.push_back(std::move(u));
				continue;
			}

			if (!entry.contains("message")) continue;
			const auto& msg = entry["message"];
			if (!msg.contains("text")) continue; // skip non-text (photos, etc.)

			Update u;
			u.update_id = id;
			if (msg.contains("chat") && msg["chat"].contains("id")) {
				u.chat_id = msg["chat"]["id"].get<int64_t>();
			}
			if (msg.contains("from")) {
				u.user_id = msg["from"].value("id", int64_t{0});
				u.username = msg["from"].value("username", std::string{});
			}
			u.text = msg.value("text", std::string{});
			out.push_back(std::move(u));
		}
	} catch (const json::exception& e) {
		std::cerr << "telegram: failed to parse getUpdates response: "
				  << e.what() << "\n";
		return {};
	}
	return out;
}

bool Client::SendMessage(int64_t chat_id, const std::string& text,
						  const std::vector<std::vector<Button>>& keyboard) {
	// Build the reply_markup once; it's only attached to the final
	// chunk so the buttons render under the last visible piece.
	json reply_markup;
	if (!keyboard.empty()) {
		json rows = json::array();
		for (const auto& row : keyboard) {
			json cols = json::array();
			for (const auto& btn : row) {
				cols.push_back({
					{"text",          btn.text},
					{"callback_data", btn.callback_data},
				});
			}
			rows.push_back(cols);
		}
		reply_markup = {{"inline_keyboard", rows}};
	}

	const std::string effective = text.empty() ? std::string{"(empty)"} : text;
	const std::vector<std::string> pieces = telegram_text::SplitForTelegram(effective);
	bool all_ok = true;

	for (size_t p = 0; p < pieces.size(); ++p) {
		const bool last = (p + 1 == pieces.size());

		json body = {
			{"chat_id", chat_id},
			{"text",    pieces[p]},
		};
		if (last && !reply_markup.is_null()) {
			body["reply_markup"] = reply_markup;
		}
		if (!PostJson("sendMessage",
		              body.dump(-1, ' ', false, json::error_handler_t::replace),
		              nullptr, 15)) {
			all_ok = false;
			break;
		}
	}
	return all_ok;
}

int64_t Client::SendMessageWithId(int64_t chat_id, const std::string& text,
									 const std::vector<std::vector<Button>>& keyboard) {
	// Only the first chunk's message_id is returned; subsequent
	// chunks (if any) aren't tracked by callers that want to edit.
	const std::string effective = text.empty() ? std::string{"(empty)"} : text;
	const std::vector<std::string> pieces = telegram_text::SplitForTelegram(effective);
	const std::string first      = pieces.empty() ? effective : pieces.front();
	const bool        only_chunk = (pieces.size() <= 1);

	json body = {
		{"chat_id", chat_id},
		{"text",    first},
	};
	if (only_chunk && !keyboard.empty()) {
		json rows = json::array();
		for (const auto& row : keyboard) {
			json cols = json::array();
			for (const auto& btn : row) {
				cols.push_back({{"text", btn.text}, {"callback_data", btn.callback_data}});
			}
			rows.push_back(cols);
		}
		body["reply_markup"] = {{"inline_keyboard", rows}};
	}

	std::string response;
	if (!PostJson("sendMessage",
	              body.dump(-1, ' ', false, json::error_handler_t::replace),
	              &response, 15)) return 0;

	int64_t message_id = 0;
	try {
		const json j = json::parse(response);
		if (j.value("ok", false) && j.contains("result")) {
			message_id = j["result"].value("message_id", int64_t{0});
		}
	} catch (const json::exception&) {}

	// Send any remaining chunks as follow-up messages (no message_id
	// returned — caller only edits the first chunk). Each piece is already
	// within budget and fence-balanced, so handing them to SendMessage one
	// at a time re-splits nothing; the keyboard rides the last one.
	for (size_t p = 1; p < pieces.size(); ++p) {
		const bool last = (p + 1 == pieces.size());
		SendMessage(chat_id, pieces[p],
			last ? keyboard : std::vector<std::vector<Button>>{});
	}
	return message_id;
}

bool Client::EditMessageText(int64_t chat_id, int64_t message_id,
							   const std::string& text,
							   const std::vector<std::vector<Button>>& keyboard) {
	if (message_id == 0) return false;
	// Telegram caps edited text at 4096. A live-edited message is a single
	// message by definition — it cannot be chunked — so an over-long one is
	// truncated with a marker. The cut lands on a UTF-8 boundary so the
	// final character is not torn into a replacement glyph, and backs off to
	// the last line break when one is close enough, so the truncation
	// marker follows a whole line rather than half a word.
	std::string body_text = text;
	if (body_text.size() > telegram_text::kChunkBudget) {
		size_t cut = telegram_text::Utf8Floor(body_text, telegram_text::kChunkBudget);
		const size_t nl = body_text.rfind('\n', cut);
		if (nl != std::string::npos && cut - nl <= 256) cut = nl;
		body_text.resize(cut);
		body_text += "\n\n[... truncated]";
	}

	json body = {
		{"chat_id",    chat_id},
		{"message_id", message_id},
		{"text",       body_text},
	};
	if (!keyboard.empty()) {
		json rows = json::array();
		for (const auto& row : keyboard) {
			json cols = json::array();
			for (const auto& btn : row) {
				cols.push_back({{"text", btn.text}, {"callback_data", btn.callback_data}});
			}
			rows.push_back(cols);
		}
		body["reply_markup"] = {{"inline_keyboard", rows}};
	}

	std::string response;
	const bool ok = PostJson("editMessageText",
	                         body.dump(-1, ' ', false, json::error_handler_t::replace),
	                         &response, 10);
	// Distinguish "message is not modified" (harmless, treat as ok)
	// from real failures (network error, rate-limit, wrong message_id)
	// so callers can fall back to sendMessage when the edit fails.
	if (!ok) {
		// Check if Telegram rejected with "message is not modified" —
		// that's cosmetically fine and should not trigger a fallback.
		try {
			const json j = nlohmann::json::parse(response);
			if (!j.value("ok", true)) {
				const std::string desc = j.value("description", std::string{});
				if (desc.find("message is not modified") != std::string::npos) {
					return true; // not actually an error
				}
			}
		} catch (...) {}
		return false;
	}
	return true;
}

bool Client::SendChatAction(int64_t chat_id, const std::string& action) {
	const json body = {
		{"chat_id", chat_id},
		{"action",  action},
	};
	return PostJson("sendChatAction", body.dump(), nullptr, 5);
}

bool Client::AnswerCallback(const std::string& callback_query_id,
							 const std::string& notice) {
	json body = {
		{"callback_query_id", callback_query_id},
	};
	if (!notice.empty()) body["text"] = notice;
	return PostJson("answerCallbackQuery", body.dump(), nullptr, 10);
}

bool Client::DeleteMessage(int64_t chat_id, int64_t message_id) {
	const json body = {
		{"chat_id",    chat_id},
		{"message_id", message_id},
	};
	return PostJson("deleteMessage", body.dump(), nullptr, 10);
}

std::atomic<bool> g_muted { false };

// ── SessionRegistry ───────────────────────────────────────────

SessionRegistry& SessionRegistry::Instance() {
	static SessionRegistry instance;
	return instance;
}

int SessionRegistry::Register(RemoteControl* session, const std::string& title,
							  const std::string& model) {
	return Register(session, title, model, nullptr, nullptr, nullptr);
}

int SessionRegistry::Register(RemoteControl* session, const std::string& title,
							  const std::string& model,
							  std::function<nlohmann::json()> historyProvider,
							  std::function<void(nlohmann::json, nlohmann::json)> historyAppender,
							  std::function<std::unique_ptr<OutputSink>()> sinkFactory) {
	std::lock_guard<std::mutex> lk(fMu);
	const int id = fNextId++;
	Entry e;
	e.id              = id;
	e.session         = session;
	e.title           = title;
	e.model           = model;
	e.historyProvider = std::move(historyProvider);
	e.historyAppender = std::move(historyAppender);
	e.sinkFactory     = std::move(sinkFactory);
	fEntries.push_back(std::move(e));
	return id;
}

void SessionRegistry::Unregister(int id) {
	std::lock_guard<std::mutex> lk(fMu);
	for (auto it = fEntries.begin(); it != fEntries.end(); ++it) {
		if (it->id == id) { fEntries.erase(it); break; }
	}
	// Drop any chat attachments that pointed at this session so a stale
	// ID never routes to a freed RemoteControl.
	for (auto it = fActiveByChat.begin(); it != fActiveByChat.end();) {
		if (it->second == id) it = fActiveByChat.erase(it);
		else ++it;
	}
}

void SessionRegistry::UpdateTitle(int id, const std::string& title) {
	std::lock_guard<std::mutex> lk(fMu);
	for (auto& e : fEntries) {
		if (e.id == id) { e.title = title; break; }
	}
}

std::vector<SessionRegistry::Entry> SessionRegistry::List() const {
	std::lock_guard<std::mutex> lk(fMu);
	return fEntries; // already kept in ascending-id insertion order.
}

RemoteControl* SessionRegistry::ActiveFor(int64_t chat_id, int* out_id) const {
	std::lock_guard<std::mutex> lk(fMu);
	auto it = fActiveByChat.find(chat_id);
	int wantId = 0;
	if (it != fActiveByChat.end()) {
		wantId = it->second;
	} else if (fEntries.size() == 1) {
		// With a single live session, default the chat to it so the
		// common case "just talk to the one session" needs no /session.
		wantId = fEntries.front().id;
	}
	if (wantId == 0) return nullptr;
	for (const auto& e : fEntries) {
		if (e.id == wantId) {
			if (out_id) *out_id = e.id;
			return e.session;
		}
	}
	return nullptr;
}

bool SessionRegistry::Resolve(int64_t chat_id, Entry* out) const {
	std::lock_guard<std::mutex> lk(fMu);
	auto it = fActiveByChat.find(chat_id);
	int wantId = 0;
	if (it != fActiveByChat.end()) {
		wantId = it->second;
	} else if (fEntries.size() == 1) {
		// Single-session default: a chat with no explicit /session still
		// routes to the only live session.
		wantId = fEntries.front().id;
	}
	if (wantId == 0) return false;
	for (const auto& e : fEntries) {
		if (e.id == wantId) {
			if (out) *out = e; // copies the std::function callbacks.
			return true;
		}
	}
	return false;
}

bool SessionRegistry::Attach(int64_t chat_id, int id) {
	std::lock_guard<std::mutex> lk(fMu);
	for (const auto& e : fEntries) {
		if (e.id == id) {
			fActiveByChat[chat_id] = id;
			return true;
		}
	}
	return false;
}

size_t SessionRegistry::Count() const {
	std::lock_guard<std::mutex> lk(fMu);
	return fEntries.size();
}

// ── RemoteControl ─────────────────────────────────────────────

bool RemoteControl::ConfigIsValid(const config::Config& cfg, std::string* reason) {
	if (!cfg.telegram.is_object()) {
		if (reason) *reason = "config.telegram is missing from config.json";
		return false;
	}
	if (cfg.telegram.value("bot_token", std::string{}).empty()) {
		if (reason) *reason = "config.telegram.bot_token is not set";
		return false;
	}
	if (!cfg.telegram.contains("allowed_user_ids")
		|| !cfg.telegram["allowed_user_ids"].is_array()
		|| cfg.telegram["allowed_user_ids"].empty()) {
		if (reason) *reason = "config.telegram.allowed_user_ids must list at least one Telegram user ID";
		return false;
	}
	return true;
}

RemoteControl::RemoteControl(const config::Config& cfg,
                              std::function<config::Auth()> authGetter,
                              const std::string& custom_system)
	: fClient(cfg.telegram.value("bot_token", std::string{})),
	  fAuthGetter(std::move(authGetter)),
	  fCustomSystem(custom_system),
	  fCfgModel(cfg.model),
	  fCfgMaxTokens(cfg.max_tokens) {
	for (const auto& v : cfg.telegram["allowed_user_ids"]) {
		if (v.is_number_integer()) fAllowed.insert(v.get<int64_t>());
	}
	// Canonical snake_case key first, then the two legacy spellings.
	fAllowDestructive = cfg.telegram.value("allow_destructive_tools",
		cfg.telegram.value("fAllowDestructiveTools",
			cfg.telegram.value("fAllowDestructivetools", false)));
}

RemoteControl::~RemoteControl() { Stop(); }

bool RemoteControl::Running() const { return fRunning.load(); }

bool RemoteControl::Preflight(std::string* reason) {
	if (!fClient.Preflight(reason)) return false;
	if (!fClient.CheckPollAvailable(reason)) return false;
	return true;
}

bool RemoteControl::Start() {
	if (fRunning.load()) return false;
	// Determine the primary user for local mirroring —
	// smallest allowed user_id.
	fPrimaryUserId = 0;
	for (const auto& id : fAllowed) {
		if (fPrimaryUserId == 0 || id < fPrimaryUserId) fPrimaryUserId = id;
	}
	fActiveChatId = fPrimaryUserId;
	// Clear the session-scoped always-allow set so approvals from a
	// previous session don't silently carry over.
	fAllowedTools.clear();
	// Re-arm the turn token: a previous Stop() cancelled it.
	fTurnLock.Reset();
	fRunning.store(true);
	fWorkerRunning.store(true);
	// Register with the process-wide session registry so /sessions and
	// /session N can see and route to this live session. The GUI registers
	// its own windows as sessions and disables this self-registration
	// (SetSelfRegister(false)) so the poller does not add a duplicate.
	if (fSelfRegister) {
		const std::string title = fSessionTitle.empty()
			? std::string("session") : fSessionTitle;
		fSessionId = SessionRegistry::Instance().Register(
			this, title, fSessionModel.empty() ? fCfgModel : fSessionModel);
	}
	fWorker = std::thread(&RemoteControl::WorkLoop, this);
	fPoller = std::thread(&RemoteControl::PollLoop, this);
	return true;
}

void RemoteControl::Stop() {
	if (!fRunning.exchange(false)) return;
	// Unregister first so no incoming update routes to a session that is
	// tearing down.
	if (fSessionId != 0) {
		SessionRegistry::Instance().Unregister(fSessionId);
		fSessionId = 0;
	}
	// Wake any thread blocked in AcquireTurn() so it sees the lock is
	// cancelled and unblocks cleanly.
	fTurnLock.Cancel();
	if (fPoller.joinable()) fPoller.join();
	fWorkerRunning.store(false);
	fWorkCv.notify_one();
	if (fWorker.joinable()) fWorker.join();
}

void RemoteControl::AcquireTurn() {
	fTurnLock.Acquire();
}

void RemoteControl::ReleaseTurn() {
	fTurnLock.Release();
}

void RemoteControl::SetSharedHistory(std::function<json()> provider) {
	fSharedHistory = std::move(provider);
}

void RemoteControl::SetSharedHistoryAppender(
		std::function<void(json, json)> appender) {
	fSharedHistoryAppend = std::move(appender);
}

// Send a "> user_text" preamble to the primary chat before a local turn
// starts streaming. Called by LocalWorker under the turn lock.
void RemoteControl::SendPromptNotice(const std::string& user_text) {
	if (!fRunning.load() || fPrimaryUserId == 0 || g_muted.load()) return;
	fClient.SendMessage(fPrimaryUserId, "> " + user_text);
}

// Set or refresh this session's title for /sessions. When the poller is
// already running, push the new label straight into the registry; before
// Start() it is just stored and applied at registration time.
void RemoteControl::SetSessionTitle(const std::string& title) {
	fSessionTitle = title;
	if (fSessionId != 0)
		SessionRegistry::Instance().UpdateTitle(fSessionId, title);
}

void RemoteControl::PollLoop() {
	// Gate solely on fRunning, not the global g_interrupted: in the GUI
	// g_interrupted is repurposed as a per-turn cancel flag, so consulting
	// it here would stop the poller the moment any chat turn is cancelled.
	// Stop() flips fRunning and aborts the in-flight long-poll via the
	// keep_running pointer handed to Client::poll.
	//
	// Consecutive failures (transport errors, HTTP 5xx, or a 409 Conflict
	// from a second poller) trigger exponential backoff so a flaky network
	// or a transient conflict does not tight-spin the loop or flood the log
	// — and the loop self-heals once the condition clears. A clean poll
	// (even one with zero updates) resets the backoff immediately.
	constexpr int kBackoffMaxSec = 60;
	int consecutiveFailures = 0;

	while (fRunning.load()) {
		bool pollError = false;
		const auto updates = fClient.poll(10, &fRunning, &pollError);
		if (!fRunning.load()) break;

		if (pollError) {
			// Cap the exponent so backoffSec maxes out at kBackoffMaxSec:
			// 1, 2, 4, 8, 16, 32, 60, 60, ...
			++consecutiveFailures;
			int backoffSec = 1;
			for (int i = 1; i < consecutiveFailures && backoffSec < kBackoffMaxSec; ++i)
				backoffSec = std::min(backoffSec * 2, kBackoffMaxSec);

			if (consecutiveFailures == 1 || consecutiveFailures % 5 == 0) {
				config::LogLine("remote-control poll failing (attempt "
					+ std::to_string(consecutiveFailures) + "), backing off "
					+ std::to_string(backoffSec) + "s");
			}

			// Sleep in short slices so Stop() takes effect promptly.
			for (int slept = 0; slept < backoffSec && fRunning.load(); ++slept)
				std::this_thread::sleep_for(std::chrono::seconds(1));
			continue;
		}

		if (consecutiveFailures > 0) {
			config::LogLine("remote-control poll recovered after "
				+ std::to_string(consecutiveFailures) + " failure(s)");
			consecutiveFailures = 0;
		}

		for (const auto& u : updates) {
			if (!fRunning.load()) break;
			if (!fAllowed.count(u.user_id)) {
				config::LogLine("remote-control reject user=" + std::to_string(u.user_id));
				continue;
			}
			// Route perm:* and choice:* button taps to the permission
			// queue so TelegramSink::AskPermission / AskChoice can drain it.
			if (u.is_callback && (u.text.rfind("perm:", 0) == 0
			                      || u.text.rfind("choice:", 0) == 0)) {
				// Answer the callback query to dismiss the loading spinner.
				fClient.AnswerCallback(u.callback_query_id);
				{
					std::lock_guard<std::mutex> lk(fPermQueue.mu);
					fPermQueue.callbacks.push_back(u.text);
				}
				fPermQueue.cv.notify_one();
				continue;
			}
			{
				std::lock_guard<std::mutex> lk(fWorkMu);
				fWorkQueue.push_back(u);
			}
			fWorkCv.notify_one();
		}
	}
}

// Handle the built-in session commands owned by the SessionRegistry:
//   /sessions      — list all live sessions with their IDs
//   /session N     — attach this chat to session N
//   /whoami        — show which session this chat is attached to
// These run before any per-session routing or turn acquisition so a
// phone can list/switch even while a Claude turn is in progress. Returns
// true when the update was one of these commands and was fully serviced.
bool RemoteControl::TryHandleSessionCommand(const Update& u) {
	if (u.is_callback || u.text.empty() || u.text.front() != '/')
		return false;

	const std::string cmd = u.text.substr(0, u.text.find(' '));
	auto& reg = SessionRegistry::Instance();

	if (cmd == "/sessions") {
		const auto entries = reg.List();
		int activeId = 0;
		reg.ActiveFor(u.chat_id, &activeId);
		std::string out = "Live sessions:\n";
		if (entries.empty()) {
			out += "(none)";
		} else {
			for (const auto& e : entries) {
				out += "#" + std::to_string(e.id) + "  " + e.title;
				if (!e.model.empty()) out += "  (" + e.model + ")";
				if (e.id == activeId) out += "  [active]";
				out += "\n";
			}
			out += "\nUse /session N to switch.";
		}
		fClient.SendMessage(u.chat_id, out);
		config::LogLine("remote-control /sessions chat=" + std::to_string(u.chat_id));
		return true;
	}

	if (cmd == "/session") {
		// Parse the numeric argument after "/session ".
		std::string arg;
		const auto sp = u.text.find(' ');
		if (sp != std::string::npos) arg = u.text.substr(sp + 1);
		// Trim surrounding whitespace.
		while (!arg.empty() && (arg.front() == ' ' || arg.front() == '\t'))
			arg.erase(arg.begin());
		while (!arg.empty() && (arg.back() == ' ' || arg.back() == '\t'))
			arg.pop_back();

		if (arg.empty()) {
			fClient.SendMessage(u.chat_id,
				"Usage: /session N  (see /sessions for IDs)");
			return true;
		}
		int id = 0;
		try {
			id = std::stoi(arg);
		} catch (const std::exception&) {
			fClient.SendMessage(u.chat_id,
				"Not a number: '" + arg + "'. Usage: /session N");
			return true;
		}
		if (reg.Attach(u.chat_id, id)) {
			int resolvedId = 0;
			reg.ActiveFor(u.chat_id, &resolvedId);
			std::string label;
			for (const auto& e : reg.List())
				if (e.id == resolvedId) label = e.title;
			fClient.SendMessage(u.chat_id,
				"Attached to session #" + std::to_string(id)
				+ (label.empty() ? "" : " (" + label + ")")
				+ ". Your messages now go there.");
			config::LogLine("remote-control /session attach chat="
				+ std::to_string(u.chat_id) + " id=" + std::to_string(id));
		} else {
			fClient.SendMessage(u.chat_id,
				"No session #" + std::to_string(id)
				+ ". Use /sessions to list.");
		}
		return true;
	}

	if (cmd == "/whoami") {
		int activeId = 0;
		reg.ActiveFor(u.chat_id, &activeId);
		if (activeId == 0) {
			fClient.SendMessage(u.chat_id,
				"Not attached to any session. Use /sessions then /session N.");
		} else {
			std::string label;
			for (const auto& e : reg.List())
				if (e.id == activeId) label = e.title;
			fClient.SendMessage(u.chat_id,
				"Attached to session #" + std::to_string(activeId)
				+ (label.empty() ? "" : " (" + label + ")") + ".");
		}
		return true;
	}

	return false;
}

// Handle slash commands that do NOT require a Claude turn — i.e. every
// slash command that ProcessUpdate handles before the final "fall through
// to SendWithTools" block.  Returns true when the command was fully
// serviced here so the caller can skip AcquireTurn() / ProcessUpdate().
// Returns false for plain prompts or passthrough-to-Claude commands so
// the caller must still go through the normal (blocking) path.
bool RemoteControl::TryHandleSlashImmediate(const Update& u_in) {
	Update u = u_in;
	if (u.is_callback) {
		// Callback taps that reach WorkLoop are never slash commands.
		return false;
	}

	const std::string who = u.username.empty()
		? std::to_string(u.user_id) : u.username;

	if (u.text.empty() || u.text.front() != '/') {
		// Plain prompt — must go through AcquireTurn / ProcessUpdate,
		// which will print the [remote who] header itself.  Return now
		// without printing so ProcessUpdate doesn't duplicate it.
		return false;
	}

	// Mirror the incoming slash command to the local terminal.
	std::cout << "\x1b""7";
	tui::PositionCursorForChat();
	std::cout << tui::Meta("[remote " + who + "] " + u.text) << "\n";
	config::LogLine("remote-control rx user=" + std::to_string(u.user_id)
			 + " text=" + u.text);

	if (u.text == "/mute") {
		if (!g_muted.exchange(true))
			fClient.SendMessage(u.chat_id,
				"Remote muted. No replies until /unmute.");
		std::cout << "\x1b""8" << std::flush;
		return true;
	}
	if (u.text == "/unmute") {
		if (g_muted.exchange(false))
			fClient.SendMessage(u.chat_id,
				"Remote unmuted. Replies will be sent again.");
		std::cout << "\x1b""8" << std::flush;
		return true;
	}
	if (u.text == "/new") {
		fUserMessages.erase(u.user_id);
		TgSend(u.chat_id, "(history cleared)");
		std::cout << "\x1b""8" << std::flush;
		return true;
	}

	if (u.text.empty() || u.text.front() != '/') {
		// Plain prompt — must go through AcquireTurn.
		return false;
	}

	const std::string cmd_word = u.text.substr(0, u.text.find(' '));
	if (cmd_word == "/exit" || cmd_word == "/quit"
			|| cmd_word == "/remote-control") {
		TgSend(u.chat_id, "(" + cmd_word + " is not available from Telegram)");
		std::cout << "\x1b""8" << std::flush;
		return true;
	}

	// All other slash commands: dispatch through commands::Dispatch.
	// If the result is Passthrough the command resolves to a plain prompt
	// and must still be handled by ProcessUpdate / AcquireTurn.
	const std::string dispatched = (u.text == "/start") ? "/help" : u.text;

	std::ostringstream capture;
	std::streambuf* old_buf = std::cout.rdbuf(capture.rdbuf());

	json& messages_ref = fUserMessages[u.user_id];
	if (!messages_ref.is_array()) messages_ref = json::array();
	int    rc_turn   = 0;
	int    rc_in     = 0;
	int    rc_out    = 0;
	bool   rc_notify = false;
	double rc_thresh = 60.0;
	std::vector<std::string> rc_urls;
	json   rc_prices = json::object();
	commands::LoopCtx ctx{fAuthGetter(), fCfgMaxTokens, fCustomSystem, rc_prices,
	                      fCfgModel, rc_turn, rc_in, rc_out,
	                      messages_ref, rc_urls, rc_notify, rc_thresh,
	                      {}};
	std::string passthrough;
	const commands::SlashAction action = commands::Dispatch(dispatched, ctx, passthrough);

	std::cout.rdbuf(old_buf);
	const std::string output = capture.str();


	if (action == commands::SlashAction::Passthrough) {
		// The command wants Claude to handle it — let WorkLoop proceed
		// through AcquireTurn.  ProcessUpdate will re-run the full
		// dispatch (including the passthrough rewrite) so we do NOT
		// consume the update here; restore cursor and tell caller it
		// needs the turn lock.
		std::cout << "\x1b""8" << std::flush;
		return false;
	}

	// Strip ANSI before sending to Telegram.
	std::string plain;
	plain.reserve(output.size());
	for (size_t i = 0; i < output.size(); ) {
		if (output[i] == '\x1b' && i + 1 < output.size() && output[i+1] == '[') {
			i += 2;
			while (i < output.size()
					&& output[i] != 'm' && output[i] != 'K'
					&& output[i] != 'H' && output[i] != 'A'
					&& output[i] != 'B' && output[i] != 'J') ++i;
			if (i < output.size()) ++i;
		} else {
			plain += output[i++];
		}
	}
	while (!plain.empty() && (plain.front() == '\n' || plain.front() == ' '))
		plain.erase(plain.begin());
	while (!plain.empty() && (plain.back() == '\n' || plain.back() == ' '))
		plain.pop_back();

	if (!plain.empty()) TgSend(u.chat_id, plain);
	std::cout << "\x1b""8" << std::flush;
	return true;
}

void RemoteControl::WorkLoop() {
	while (fWorkerRunning.load()) {
		Update job;
		{
			std::unique_lock<std::mutex> lk(fWorkMu);
			fWorkCv.wait(lk, [&]{
				return !fWorkQueue.empty() || !fWorkerRunning.load();
			});
			if (!fWorkerRunning.load()) break;
			job = fWorkQueue.front();
			fWorkQueue.pop_front();
		}
		// Session registry commands (/sessions, /session N, /whoami) are
		// handled first and never block on a turn, so a phone can list and
		// switch sessions even while a Claude turn is running.
		if (TryHandleSessionCommand(job)) continue;
		// Slash commands that don't invoke Claude are handled here
		// immediately — without waiting for AcquireTurn() — so the
		// Telegram user can always use /help, /mute, /new, etc. even
		// while a long Claude turn is in progress locally or via a
		// prior Telegram message.
		if (TryHandleSlashImmediate(job)) continue;
		// RAII so the token is released however ProcessUpdate exits: it
		// runs a whole turn, and an early return on a tear-down check
		// must not strand every later turn behind a token nobody holds.
		TurnScope scope(this);
		ProcessUpdate(job);
	}
}

void RemoteControl::TgSend(int64_t chat, const std::string& text) {
	if (g_muted.load()) return;
	fClient.SendMessage(chat, text);
}

void RemoteControl::ProcessUpdate(const Update& u_in) {
	// Copy so we can rewrite u.text on Passthrough below.
	Update u = u_in;
	if (u.is_callback) fClient.AnswerCallback(u.callback_query_id);

	const std::string who = u.username.empty()
		? std::to_string(u.user_id) : u.username;

	// Save cursor, blank the input row, move to scroll-region bottom.
	// RAII guard restores on every exit path so libedit stays clean.
	std::cout << "\x1b""7";
	tui::ClearInputRow();
	tui::PositionCursorForChat();
	const std::string user_prompt = tui::UserPrompt();
	struct CursorGuard {
		const std::string& prompt;
		~CursorGuard() {
			tui::RepaintInputRow(prompt);
			std::cout << "\x1b""8" << std::flush;
		}
	} _guard{user_prompt};

	std::cout << tui::Meta("[remote " + who + "] " + u.text) << "\n";
	config::LogLine("remote-control rx user=" + std::to_string(u.user_id)
			 + " text=" + u.text);

	if (u.text == "/mute") {
		if (!g_muted.exchange(true))
			fClient.SendMessage(u.chat_id, "Remote muted. No replies until /unmute.");
		return;
	}
	if (u.text == "/unmute") {
		if (g_muted.exchange(false))
			fClient.SendMessage(u.chat_id, "Remote unmuted. Replies will be sent again.");
		return;
	}
	if (u.text == "/new") {
		fUserMessages.erase(u.user_id);
		TgSend(u.chat_id, "(history cleared)");
		return;
	}
	if (!u.text.empty() && u.text.front() == '/') {
		const std::string cmd_word = u.text.substr(0, u.text.find(' '));
		if (cmd_word == "/exit" || cmd_word == "/quit"
				|| cmd_word == "/remote-control") {
			TgSend(u.chat_id, "(" + cmd_word + " is not available from Telegram)");
			return;
		}
		const std::string dispatched = (u.text == "/start") ? "/help" : u.text;

		std::ostringstream capture;
		std::streambuf* old_buf = std::cout.rdbuf(capture.rdbuf());

		json& messages_ref = fUserMessages[u.user_id];
		if (!messages_ref.is_array()) messages_ref = json::array();
		int    rc_turn = 0, rc_in = 0, rc_out = 0;
		bool   rc_notify = false;
		double rc_thresh = 60.0;
		std::vector<std::string> rc_urls;
		json rc_prices = json::object();
		commands::LoopCtx ctx{fAuthGetter(), fCfgMaxTokens, fCustomSystem, rc_prices,
		                      fCfgModel, rc_turn, rc_in, rc_out,
		                      messages_ref, rc_urls, rc_notify, rc_thresh, {}};
		std::string passthrough;
		const commands::SlashAction action = commands::Dispatch(dispatched, ctx, passthrough);
		std::cout.rdbuf(old_buf);
		const std::string output = capture.str();

		// Strip ANSI before sending to Telegram.
		std::string plain;
		plain.reserve(output.size());
		for (size_t i = 0; i < output.size(); ) {
			if (output[i] == '\x1b' && i + 1 < output.size() && output[i+1] == '[') {
				i += 2;
				while (i < output.size()
						&& output[i] != 'm' && output[i] != 'K'
						&& output[i] != 'H' && output[i] != 'A'
						&& output[i] != 'B' && output[i] != 'J') ++i;
				if (i < output.size()) ++i;
			} else { plain += output[i++]; }
		}
		while (!plain.empty() && (plain.front() == '\n' || plain.front() == ' '))
			plain.erase(plain.begin());
		while (!plain.empty() && (plain.back() == '\n' || plain.back() == ' '))
			plain.pop_back();

		if (action == commands::SlashAction::Passthrough) {
			u.text = passthrough;
			// Fall through to normal Claude turn below.
		} else {
			if (!plain.empty()) TgSend(u.chat_id, plain);
			return;
		}
	}

	// ── Claude turn via TelegramSink ──────────────────────────────────────
	json& msgs = fUserMessages[u.user_id];
	if (!msgs.is_array()) msgs = json::array();

	fActiveChatId.store(u.chat_id);

	// Resolve which live session this chat is attached to (Phase 2a). The
	// resolved entry supplies the conversation history and a factory for a
	// window-bound mirror sink so the reply streams into the target
	// window's GUI as well as the phone. Falls back to the legacy
	// fSharedHistory* members when no entry resolves (single-surface CLI
	// or an unrouted chat), preserving the original behaviour.
	SessionRegistry::Entry routed;
	const bool haveRoute = SessionRegistry::Instance().Resolve(u.chat_id, &routed);

	auto historyProvider = (haveRoute && routed.historyProvider)
		? routed.historyProvider : fSharedHistory;
	auto historyAppender = (haveRoute && routed.historyAppender)
		? routed.historyAppender : fSharedHistoryAppend;

	const json snapshot = msgs;
	msgs.push_back({{"role", "user"}, {"content", u.text}});

	// Build the messages array: routed session's shared history (if any) +
	// this user's per-chat thread.
	json call_msgs;
	if (historyProvider) {
		call_msgs = historyProvider();
		for (const auto& m : msgs) call_msgs.push_back(m);
	} else {
		call_msgs = msgs;
	}

	const config::Auth auth = fAuthGetter();
	if (auth.kind == config::AuthKind::None) {
		const std::string err =
			"(error: authentication expired \xE2\x80\x94 "
			"run `claude logout && claude login` on the server)";
		if (!g_muted.load()) fClient.SendMessage(u.chat_id, err);
		msgs = snapshot;
		config::LogLine("remote-control tx user=" + std::to_string(u.user_id)
				 + " -> auth expired");
		fActiveChatId.store(fPrimaryUserId);
		return;
	}

	// Stack-allocate TelegramSink for the lifetime of this one turn.
	// No globals needed — the sink carries all state internally.
	TelegramSink tg_sink(fClient, u.chat_id, fAllowDestructive,
	                     fAllowedTools, fPermQueue);

	if (!g_muted.load())
		tg_sink.BeginMessage("assistant");

	// When the routed session offers a window-bound mirror, build it and
	// tee the reply into both the phone and that window's GUI. The phone
	// (TelegramSink) is the PRIMARY sink so permission prompts go to the
	// person who sent the prompt; the window GuiSink is a passive mirror.
	std::unique_ptr<OutputSink> mirror;
	std::unique_ptr<TeeSink>    tee;
	OutputSink* active = &tg_sink;
	if (haveRoute && routed.sinkFactory) {
		mirror = routed.sinkFactory();
		if (mirror) {
			tee = std::make_unique<TeeSink>(&tg_sink, mirror.get());
			active = tee.get();
		}
	}

	std::cout << tui::ClaudePrompt();
	const std::string effective_system = config::ComposeSystem(fCustomSystem);
	const auto result = api::SendWithTools(auth, fCfgModel, fCfgMaxTokens,
	                                       call_msgs, effective_system,
	                                       g_muted.load() ? nullptr : active);
	std::cout << "\n";
	fActiveChatId.store(fPrimaryUserId);

	if (!g_muted.load())
		tg_sink.EndMessage();

	if (result.exit_code != 0 || result.assistant_text.empty()) {
		msgs = snapshot;
		config::LogLine("remote-control tx user=" + std::to_string(u.user_id)
				 + " -> error");
		return;
	}

	// Append to this user's Telegram thread for context on next turn.
	const json assistant_msg = {{"role", "assistant"},
	                             {"content", result.assistant_text}};
	msgs.push_back(assistant_msg);

	// Write-back to the routed session's local history (REPL/GUI).
	//
	// Re-park the cursor at the chat scroll-region bottom first. The
	// preamble above parked it once, but that was BEFORE the turn: the
	// Esc guard inside api::SendWithTools takes the cursor over
	// (SetGuardOwnsCursor), paints the draft on the input row and emits
	// stray newlines, so by now it can sit outside the scroll region.
	// The CLI appender renders the reply at the cursor, and anything
	// written on or below the fixed frame is erased moments later by
	// CursorGuard's RepaintInputRow and the next status repaint — the
	// reply reached the phone and the local terminal showed blank lines.
	// A no-op when no status frame is active (GUI, piped output).
	if (historyAppender) {
		tui::PositionCursorForChat();
		const json user_msg = msgs[msgs.size() - 2];
		historyAppender(user_msg, assistant_msg);
	}

	config::LogLine("remote-control tx user=" + std::to_string(u.user_id)
			 + " out=" + std::to_string(result.output_tokens));
}

} // namespace telegram
