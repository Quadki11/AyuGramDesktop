/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "api/api_transcribes.h"

#include "api/api_common.h"
#include "api/api_text_entities.h"
#include "apiwrap.h"
#include "ayu/ayu_settings.h"
#include "base/flat_map.h"
#include "data/components/ephemeral_messages.h"
#include "data/data_channel.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_file_origin.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_helpers.h"
#include "history/history_item_transcription.h"
#include "lang/lang_keys.h"
#include "main/main_account.h"
#include "main/main_app_config.h"
#include "main/main_session.h"
#include "main/main_session_settings.h"
#include "settings/sections/settings_dictation.h"
#include "speech/speech_settings.h"
#include "speech/speech_transcriber.h"
#include "spellcheck/spellcheck_types.h"
#include "ui/layers/generic_box.h"
#include "ui/text/text.h"
#include "window/window_session_controller.h"

#include <QtCore/QFile>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QUrl>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QHttpMultiPart>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkReply>
#include <QtNetwork/QNetworkRequest>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>

#include <memory>
#include <vector>

namespace Api {
namespace {

constexpr auto kShownTextLimit = 0x8000; // Ui::Text::String parses no more

[[nodiscard]] DocumentData *ItemDocument(not_null<HistoryItem*> item) {
	const auto media = item->media();
	return media ? media->document() : nullptr;
}

[[nodiscard]] int Milliseconds(float64 seconds) {
	return int(base::SafeRound(seconds * 1000.));
}

void AppendUnits(
		Transcribes::Entry &entry,
		const std::vector<Speech::Transcriber::Unit> &units) {
	for (const auto &unit : units) {
		if (!entry.result.isEmpty() && !unit.join) {
			entry.result.append(QChar(' '));
		}
		entry.units.push_back(AppendTranscriptionUnit(
			entry.result,
			unit.text,
			unit.start,
			unit.end));
	}
}

void ShowDictationSettings(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	if (const auto window = peer->session().tryResolveWindow(peer)) {
		window->show(Box(Settings::DictationBox, window->uiShow()));
	}
}

} // namespace

Transcribes::Transcribes(not_null<ApiWrap*> api)
: _session(&api->session())
, _api(&api->instance()) {
	crl::on_main(_session, [=] {
		Speech::VoiceOnDeviceValue(
			_session
		) | rpl::on_next([=](bool onDevice) {
			setOnDevice(onDevice);
		}, _session->lifetime());

		_session->account().sessionChanges(
		) | rpl::on_next([=] {
			_localId = FullMsgId();
			_local = nullptr;
		}, _session->lifetime());
	});
}

Transcribes::~Transcribes() {
	Ayu::AITranscribe::CancelSession(_session);
}

bool Transcribes::isRated(not_null<HistoryItem*> item) const {
	const auto transcriptionId = entry(item).transcriptionId;
	return transcriptionId
		&& _session->settings().isTranscriptionRated(transcriptionId);
}

void Transcribes::rate(not_null<HistoryItem*> item, bool isGood) {
	const auto transcriptionId = entry(item).transcriptionId;
	if (!transcriptionId) {
		return;
	}
	_api.request(MTPmessages_RateTranscribedAudio(
		item->history()->peer->input(),
		MTP_int(item->id),
		MTP_long(transcriptionId),
		MTP_bool(isGood))).send();
	_session->settings().markTranscriptionAsRated(transcriptionId);
	_session->saveSettings();
}

bool Transcribes::freeFor(not_null<HistoryItem*> item) const {
	if (const auto channel = item->history()->peer->asMegagroup()) {
		const auto owner = &channel->owner();
		return channel->levelHint() >= owner->groupFreeTranscribeLevel();
	}
	return false;
}

bool Transcribes::trialsSupport() {
	if (ayuTranscribeActive()) {
		// Ayu AI transcription is always "supported": this keeps the
		// transcribe buttons visible without a Telegram Premium.
		return true;
	}
	if (!_trialsSupport) {
		const auto count = _session->appConfig().get<int>(
			u"transcribe_audio_trial_weekly_number"_q,
			0);
		const auto until = _session->appConfig().get<int>(
			u"transcribe_audio_trial_cooldown_until"_q,
			0);
		_trialsSupport = (count > 0) || (until > 0);
	}
	return *_trialsSupport;
}

TimeId Transcribes::trialsRefreshAt() {
	if (_trialsRefreshAt < 0) {
		_trialsRefreshAt = _session->appConfig().get<int>(
			u"transcribe_audio_trial_cooldown_until"_q,
			0);
	}
	return _trialsRefreshAt;
}

int Transcribes::trialsCount() {
	if (_trialsCount < 0) {
		_trialsCount = _session->appConfig().get<int>(
			u"transcribe_audio_trial_weekly_number"_q,
			-1);
		return std::max(_trialsCount, 0);
	}
	return _trialsCount;
}

crl::time Transcribes::trialsMaxLengthMs() const {
	return 1000 * _session->appConfig().get<int>(
		u"transcribe_audio_trial_duration_max"_q,
		300);
}

void Transcribes::toggle(not_null<HistoryItem*> item) {
	const auto id = item->fullId();
	if (item->Has<HistoryMessageTranscription>()) {
		auto &entry = _map[id];
		entry.saved = true;
		entry.shown = !entry.shown;
		_session->data().requestItemResize(item);
		return;
	}
	auto i = _map.find(id);
	if (i != _map.end() && i->second.saved) {
		retireSaved(id);
		i = _map.find(id);
	}
	if (i == _map.end()) {
		if (ayuTranscribeActive()) {
			aiTranscribe(item);
		} else if (onDevice(item)) {
			transcribeLocally(item);
		} else {
			load(item);
		}
		_session->data().requestItemResize(item);
	} else if (i->second.local
		&& (i->second.pending || i->second.result.isEmpty())) {
		forget(id);
		_session->data().requestItemResize(item);
	} else if (!i->second.requestId) {
		i->second.shown = !i->second.shown;
		if (i->second.roundview) {
			_session->data().requestItemViewRefresh(item);
		}
		_session->data().requestItemResize(item);
	}
}

void Transcribes::toggleSummary(not_null<HistoryItem*> item) {
	const auto id = item->fullId();
	auto i = _summaries.find(id);
	if (i == _summaries.end()) {
		summarize(item);
	} else if (!i->second.loading) {
		auto &entry = i->second;
		if (entry.result.empty()) {
			summarize(item);
		} else {
			entry.shown = entry.premiumRequired ? false : !entry.shown;
			_session->data().requestItemResize(item);
			if (entry.shown) {
				_session->data().requestItemShowHighlight(item);
			}
		}
	}
}

const Transcribes::Entry &Transcribes::entry(
		not_null<HistoryItem*> item) const {
	static auto empty = Entry();
	const auto i = _map.find(item->fullId());
	return (i != _map.end()) ? i->second : empty;
}

bool Transcribes::savedShown(not_null<HistoryItem*> item) {
	const auto id = item->fullId();
	const auto i = _map.find(id);
	if (i == _map.end()) {
		return false;
	} else if (!item->Has<HistoryMessageTranscription>()) {
		if (i->second.saved) {
			retireSaved(id);
		}
		return false;
	}
	i->second.saved = true;
	return i->second.shown;
}

void Transcribes::markSearched(not_null<HistoryItem*> item) {
	auto &entry = _map[item->fullId()];
	entry.saved = true;
	entry.searched = true;
}

void Transcribes::collapseSaved(not_null<History*> history) {
	auto changed = std::vector<FullMsgId>();
	auto retired = std::vector<FullMsgId>();
	const auto collapse = [&](PeerId peer) {
		auto i = _map.lower_bound(
			FullMsgId(peer, std::numeric_limits<int64>::min()));
		for (; i != _map.end() && i->first.peer == peer; ++i) {
			auto &entry = i->second;
			if (!entry.saved) {
				const auto item = _session->data().message(i->first);
				if (!item || !item->Has<HistoryMessageTranscription>()) {
					continue;
				}
			}
			if (entry.shown || entry.searched) {
				changed.push_back(i->first);
			}
			if (entry.requestId || entry.transcriptionId) {
				entry.shown = false;
				entry.searched = false;
			} else {
				retired.push_back(i->first);
			}
		}
	};
	collapse(history->peer->id);
	if (const auto migrated = history->migrateFrom()) {
		collapse(migrated->peer->id);
	}
	for (const auto &id : retired) {
		forget(id);
	}
	for (const auto &id : changed) {
		requestResize(id);
	}
}

bool Transcribes::onDevice(not_null<HistoryItem*> item) const {
	if (ayuTranscribeActive()) {
		// Ayu AI transcription replaces the on-device requirement: any
		// voice message can be transcribed without Telegram Premium.
		return true;
	}
	if (!_onDevice) {
		return false;
	}
	const auto document = ItemDocument(item);
	return document && document->isVoiceMessage();
}

bool Transcribes::ayuTranscribeActive() const {
	return Ayu::AITranscribe::Active();
}

void Transcribes::aiTranscribe(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	}
	const auto id = item->fullId();
	const auto document = ItemDocument(item);
	auto &entry = _map.emplace(id).first->second;
	entry.shown = true;
	entry.failed = false;
	entry.pending = true;
	entry.local = true;
	entry.round = document && document->isVideoMessage();
	if (entry.round) {
		entry.roundview = true;
	}
	Ayu::AITranscribe::Transcribe(
		item,
		[=](const QString &text) {
			crl::on_main(_session, [=] {
				auto &entry = _map[id];
				entry.pending = false;
				if (!text.isEmpty()) {
					entry.result = text;
				} else {
					entry.failed = true;
				}
				if (const auto item = _session->data().message(id)) {
					if (entry.roundview) {
						_session->data().requestItemViewRefresh(item);
					}
					_session->data().requestItemResize(item);
				}
			});
		},
		[=](const QString &error) {
			crl::on_main(_session, [=] {
				auto &entry = _map[id];
				entry.pending = false;
				entry.failed = true;
				if (const auto item = _session->data().message(id)) {
					if (entry.roundview) {
						_session->data().requestItemViewRefresh(item);
					}
					_session->data().requestItemResize(item);
					const auto peer = item->history()->peer;
					if (const auto window = peer->session().tryResolveWindow(peer)) {
						window->uiShow()->showToast(
							u"Voice transcription failed: %1"_q.arg(error));
					}
				}
			});
		});
}

const SummaryEntry &Transcribes::summary(
		not_null<const HistoryItem*> item) const {
	static const auto empty = SummaryEntry();
	const auto i = _summaries.find(item->fullId());
	return (i != _summaries.end()) ? i->second : empty;
}

void Transcribes::apply(const MTPDupdateTranscribedAudio &update) {
	const auto id = update.vtranscription_id().v;
	const auto i = _ids.find(id);
	if (i == _ids.end()) {
		return;
	}
	const auto j = _map.find(i->second);
	if (j == _map.end()) {
		return;
	}
	const auto text = qs(update.vtext());
	j->second.units = TranscriptionUnits(
		text,
		j->second.round ? nullptr : update.vtimestamps());
	j->second.result = text;
	j->second.pending = update.is_pending();
	if (const auto item = _session->data().message(i->second)) {
		if (j->second.roundview) {
			_session->data().requestItemViewRefresh(item);
		}
		_session->data().requestItemResize(item);
	}
}

void Transcribes::whenSent(
		rpl::producer<HistoryTranscription> transcription,
		const SendAction &action,
		Fn<void(HistoryTranscription)> send) {
	const auto plain = !transcription
		|| action.options.ttlSeconds
		|| _session->ephemeralMessages().isEphemeralBotReply(
			action.replyTo.messageId);
	if (plain) {
		send({});
		return;
	}
	const auto id = ++_sendingId;
	std::move(transcription) | rpl::take(
		1
	) | rpl::on_next([=](HistoryTranscription value) {
		crl::on_main(_session, [=] {
			_sending.remove(id);
		});
		send(std::move(value));
	}, _sending[id]);
}

void Transcribes::load(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	}
	const auto toggleRound = [](not_null<HistoryItem*> item, Entry &entry) {
		if (const auto media = item->media()) {
			if (const auto document = media->document()) {
				if (document->isVideoMessage()) {
					entry.roundview = true;
					document->owner().requestItemViewRefresh(item);
				}
			}
		}
	};
	const auto id = item->fullId();
	const auto requestId = _api.request(MTPmessages_TranscribeAudio(
		item->history()->peer->input(),
		MTP_int(item->id)
	)).done([=](const MTPmessages_TranscribedAudio &result) {
		const auto &data = result.data();

		{
			const auto trialsCountChanged = data.vtrial_remains_num()
				&& (_trialsCount != data.vtrial_remains_num()->v);
			if (trialsCountChanged) {
				_trialsCount = data.vtrial_remains_num()->v;
			}
			const auto refreshAtChanged = data.vtrial_remains_until_date()
				&& (_trialsRefreshAt != data.vtrial_remains_until_date()->v);
			if (refreshAtChanged) {
				_trialsRefreshAt = data.vtrial_remains_until_date()->v;
			}
			if (trialsCountChanged) {
				ShowTrialTranscribesToast(_trialsCount, _trialsRefreshAt);
			}
		}

		auto &entry = _map[id];
		entry.requestId = 0;
		entry.pending = data.is_pending();
		entry.result = qs(data.vtext());
		entry.units = TranscriptionUnits(
			entry.result,
			entry.round ? nullptr : data.vtimestamps());
		entry.transcriptionId = data.vtranscription_id().v;
		_ids.emplace(entry.transcriptionId, id);
		if (const auto item = _session->data().message(id)) {
			toggleRound(item, entry);
			_session->data().requestItemResize(item);
		}
	}).fail([=](const MTP::Error &error) {
		auto &entry = _map[id];
		entry.requestId = 0;
		entry.pending = false;
		entry.failed = true;
		if (error.type() == u"MSG_VOICE_TOO_LONG"_q) {
			entry.toolong = true;
		}
		if (const auto item = _session->data().message(id)) {
			toggleRound(item, entry);
			_session->data().requestItemResize(item);
		}
	}).send();
	const auto document = ItemDocument(item);
	auto &entry = _map.emplace(id).first->second;
	entry.requestId = requestId;
	entry.shown = true;
	entry.failed = false;
	entry.pending = false;
	entry.round = document && document->isVideoMessage();
}

void Transcribes::transcribeLocally(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	} else if (const auto previous = _localId) {
		forget(previous);
		requestResize(previous);
	}
	const auto id = item->fullId();
	auto &entry = _map.emplace(id).first->second;
	entry.shown = true;
	entry.pending = true;
	entry.local = true;
	_localId = id;
	_local = std::make_unique<Speech::Transcriber>(
		ItemDocument(item),
		id,
		[=](std::vector<Speech::Transcriber::Unit> units) {
			auto &entry = _map[id];
			const auto shown = (entry.result.size() < kShownTextLimit);
			AppendUnits(entry, units);
			if (shown) {
				requestResize(id);
			}
		},
		[=](Speech::TranscriptionResult result) {
			localFinished(id, result);
		});
	_local->start();
}

void Transcribes::localFinished(
		FullMsgId id,
		Speech::TranscriptionResult result) {
	using Result = Speech::TranscriptionResult;
	_localId = FullMsgId();
	_local = nullptr;
	auto &entry = _map[id];
	entry.pending = false;
	if (result == Result::Done) {
		entry.unrecognized = entry.result.isEmpty();
	} else if (result == Result::TooLong) {
		entry.failed = true;
		entry.toolong = true;
	} else {
		_map.remove(id);
	}
	if (const auto item = _session->data().message(id)) {
		_session->data().requestItemResize(item);
		if (result == Result::Unavailable) {
			ShowDictationSettings(item);
		}
	}
}

void Transcribes::setOnDevice(bool onDevice) {
	if (_onDevice == onDevice) {
		return;
	}
	_onDevice = onDevice;
	auto forgotten = std::vector<FullMsgId>();
	for (const auto &[id, entry] : _map) {
		if (!entry.round && !entry.saved && entry.local != onDevice) {
			forgotten.push_back(id);
		}
	}
	for (const auto &id : forgotten) {
		forget(id);
	}
	if (_session->premium()) {
		for (const auto &id : forgotten) {
			requestResize(id);
		}
	} else {
		_session->data().requestVoiceMessagesResize();
	}
}

void Transcribes::retireSaved(FullMsgId id) {
	auto &entry = _map[id];
	if ((entry.requestId || entry.transcriptionId)
		&& (entry.round || entry.local == _onDevice)) {
		entry.saved = false;
		entry.shown = false;
	} else {
		forget(id);
	}
}

void Transcribes::forget(FullMsgId id) {
	const auto entry = _map.take(id);
	if (!entry) {
		return;
	} else if (entry->requestId) {
		_api.request(entry->requestId).cancel();
	}
	if (entry->transcriptionId) {
		_ids.remove(entry->transcriptionId);
	}
	if (_localId == id) {
		_localId = FullMsgId();
		_local = nullptr;
	}
	Ayu::AITranscribe::Cancel(id);
}

void Transcribes::requestResize(FullMsgId id) {
	if (const auto item = _session->data().message(id)) {
		_session->data().requestItemResize(item);
	}
}

void Transcribes::summarize(not_null<HistoryItem*> item) {
	if (!item->isHistoryEntry() || item->isLocal()) {
		return;
	}

	const auto id = item->fullId();
	const auto translatedTo = item->history()->translatedTo();
	const auto langCode = translatedTo
		? translatedTo.twoLetterCode()
		: QString();
	const auto requestId = _api.request(MTPmessages_SummarizeText(
		langCode.isEmpty()
			? MTP_flags(0)
			: MTP_flags(MTPmessages_summarizeText::Flag::f_to_lang),
		item->history()->peer->input(),
		MTP_int(item->id),
		langCode.isEmpty() ? MTPstring() : MTP_string(langCode),
		MTPstring() // tone
	)).done([=](const MTPTextWithEntities &result) {
		const auto &data = result.data();
		auto &entry = _summaries[id];
		entry.requestId = 0;
		entry.loading = false;
		entry.premiumRequired = false;
		entry.languageId = translatedTo;
		entry.result = TextWithEntities(
			qs(data.vtext()),
			Api::EntitiesFromMTP(_session, data.ventities().v));
		if (const auto item = _session->data().message(id)) {
			_session->data().requestItemTextRefresh(item);
			_session->data().requestItemShowHighlight(item);
		}
	}).fail([=](const MTP::Error &error) {
		auto &entry = _summaries[id];
		if (error.type() == u"SUMMARY_FLOOD_PREMIUM"_q) {
			entry.premiumRequired = true;
		}
		entry.requestId = 0;
		entry.shown = false;
		entry.loading = false;
		if (const auto item = _session->data().message(id)) {
			_session->data().requestItemTextRefresh(item);
		}
	}).send();

	auto &entry = _summaries.emplace(id).first->second;
	entry.requestId = requestId;
	entry.shown = true;
	entry.loading = true;

	item->setHasSummaryEntry();
	_session->data().requestItemResize(item);
}

void Transcribes::checkSummaryToTranslate(FullMsgId id) {
	const auto i = _summaries.find(id);
	if (i == _summaries.end() || i->second.result.empty()) {
		return;
	}
	const auto item = _session->data().message(id);
	if (!item) {
		return;
	}
	const auto translatedTo = item->history()->translatedTo();
	if (i->second.languageId != translatedTo) {
		i->second.result = tr::lng_contacts_loading(tr::now, tr::italic);
		summarize(item);
	}
}

std::vector<Data::TranscriptionUnit> TranscriptionUnits(
		const QString &text,
		const MTPVector<MTPTranscriptionTimestamp> *timestamps) {
	if (!timestamps) {
		return {};
	}
	struct Stamp {
		int offset = 0;
		int time = 0;
	};
	const auto size = int(text.size());
	auto stamps = std::vector<Stamp>();
	stamps.reserve(timestamps->v.size());
	for (const auto &timestamp : timestamps->v) {
		const auto &data = timestamp.data();
		auto offset = data.voffset().v;
		const auto time = data.vtime_ms().v;
		if (offset > 0 && offset < size && text[offset].isLowSurrogate()) {
			--offset;
		}
		if (offset < 0
			|| offset >= size
			|| time < 0
			|| (!stamps.empty()
				&& (offset <= stamps.back().offset
					|| time < stamps.back().time))) {
			continue;
		}
		stamps.push_back({ offset, time });
	}
	const auto separator = [&](int position) {
		return text[position].isSpace()
			|| Ui::Text::IsWordSeparator(text, position);
	};
	auto result = std::vector<Data::TranscriptionUnit>();
	result.reserve(stamps.size());
	for (auto i = 0, count = int(stamps.size()); i != count; ++i) {
		const auto next = (i + 1 < count) ? &stamps[i + 1] : nullptr;
		const auto limit = next ? next->offset : size;
		auto from = stamps[i].offset;
		while (from < limit && separator(from)) {
			++from;
		}
		auto till = from;
		while (till < limit && !separator(till)) {
			++till;
		}
		if (from < till) {
			result.push_back({
				.from = from,
				.till = till,
				.startMs = stamps[i].time,
				.endMs = (next ? next : &stamps[i])->time,
			});
		}
	}
	return result;
}

Data::TranscriptionUnit AppendTranscriptionUnit(
		QString &text,
		const QString &unit,
		float64 start,
		float64 end) {
	const auto from = int(text.size());
	text.append(unit);
	return {
		.from = from,
		.till = int(text.size()),
		.startMs = Milliseconds(start),
		.endMs = Milliseconds(end),
	};
}

MTPVector<MTPTranscriptionTimestamp> TranscriptionTimestamps(
		const HistoryMessageTranscription *saved) {
	auto result = QVector<MTPTranscriptionTimestamp>();
	if (saved) {
		result.reserve(saved->units.size());
		for (const auto &unit : saved->units) {
			result.push_back(MTP_transcriptionTimestamp(
				MTP_int(unit.from),
				MTP_int(unit.startMs)));
		}
	}
	return MTP_vector<MTPTranscriptionTimestamp>(std::move(result));
}

bool IsTranscriptionError(const QString &type) {
	const auto list = std::array{
		u"MESSAGE_EMPTY"_q,
		u"MESSAGE_TOO_LONG"_q,
		u"TRANSCRIPTION_TIMESTAMPS_INVALID"_q,
		u"MEDIA_INVALID"_q,
		u"TTL_MEDIA_INVALID"_q,
	};
	return ranges::contains(list, type);
}

void ClearSentTranscription(not_null<HistoryItem*> item) {
	item->setText({});
	item->invalidateChatListEntry();
	item->history()->owner().requestItemTextRefresh(item);
}

} // namespace Api

// AyuGram: AI voice message transcription, ported from entinyGram for
// Android. Voice and round video messages are sent to an AI provider of
// the user's choice (OpenAI, Groq, Google Gemini or any OpenAI-compatible
// endpoint, including local whisper.cpp servers), so no Telegram Premium
// subscription is required.
namespace Ayu::AITranscribe {
namespace {

// Mirrors entinyGram limits: providers reject most files above 25-32 MB.
constexpr auto kMaxFileBytes = qint64(32 * 1024 * 1024);

// Gemini accepts the audio only as inline base64 JSON, keep it smaller
// than the request limits of the provider.
constexpr auto kMaxInlineBytes = qint64(14 * 1024 * 1024);

constexpr auto kUploadTimeoutMs = 120 * 1000;
constexpr auto kDownloadTimeoutMs = 60 * 1000;

using Provider = AiTranscribeProvider;

class RequestState final : public QObject {
public:
	RequestState(
		FullMsgId id,
		Main::Session *session,
		Fn<void(const QString &text)> done,
		Fn<void(const QString &error)> fail)
	: QObject(nullptr)
	, id(id)
	, session(session)
	, done(std::move(done))
	, fail(std::move(fail)) {
	}

	~RequestState() override = default;

	FullMsgId id;
	Main::Session *session = nullptr;
	std::shared_ptr<Data::DocumentMedia> media;
	QPointer<QNetworkReply> reply;
	QByteArray audio;
	bool gemini = false;
	Fn<void(const QString &text)> done;
	Fn<void(const QString &error)> fail;
	rpl::lifetime loadLifetime;
	QTimer downloadTimer;

};

QNetworkAccessManager &Manager() {
	// Called on the main thread only, so this is safe and lazy.
	static auto result = QNetworkAccessManager();
	return result;
}

base::flat_map<FullMsgId, std::unique_ptr<RequestState>> &Requests() {
	static auto result = base::flat_map<
		FullMsgId,
		std::unique_ptr<RequestState>>();
	return result;
}

void Remove(RequestState *state) {
	Expects(state != nullptr);
	if (const auto reply = state->reply.data()) {
		state->reply = nullptr;
		reply->abort();
		reply->deleteLater();
	}
	Requests().remove(state->id);
}

void Fail(not_null<RequestState*> state, const QString &error) {
	const auto fail = state->fail;
	Remove(state);
	fail(error);
}

[[nodiscard]] QString Trimmed(const QString &value) {
	return value.trimmed();
}

[[nodiscard]] QString CurrentModel() {
	const auto &settings = AyuSettings::getInstance();
	const auto model = Trimmed(settings.aiTranscribeModel());
	return model.isEmpty()
		? DefaultModel(int(settings.aiTranscribeProvider()))
		: model;
}

[[nodiscard]] QString CurrentLanguage() {
	return Trimmed(AyuSettings::getInstance().aiTranscribeLanguage());
}

[[nodiscard]] QString CurrentPrompt() {
	return Trimmed(AyuSettings::getInstance().aiTranscribePrompt());
}

[[nodiscard]] QString CurrentApiKey() {
	return Trimmed(AyuSettings::getInstance().aiTranscribeApiKey());
}

[[nodiscard]] QUrl ResolveUrl(
		const QString &rawBase,
		const QString &path,
		QString *error) {
	auto base = Trimmed(rawBase);
	while (base.endsWith('/')) {
		base.chop(1);
	}
	if (base.isEmpty()) {
		*error = u"URL is empty"_q;
		return QUrl();
	}
	auto url = QUrl::fromUserInput(base);
	if (!url.isValid() || url.host().isEmpty()) {
		*error = u"Invalid URL: %1"_q.arg(base);
		return QUrl();
	}
	const auto host = url.host();
	const auto loopback = (host.toLower() == u"localhost"_q)
		|| QHostAddress(host).isLoopback();
	if (url.scheme() == u"https") {
		// Any https URL is fine.
	} else if (url.scheme() == u"http" && loopback) {
		// Local whisper.cpp / LocalAI servers are a valid use case.
	} else {
		*error = u"Only https URLs are allowed (%1)"_q.arg(base);
		return QUrl();
	}
	auto pathPart = url.path();
	while (pathPart.endsWith('/')) {
		pathPart.chop(1);
	}
	url.setPath(pathPart + path);
	return url;
}

[[nodiscard]] QByteArray ReadAudioBytes(not_null<RequestState*> state) {
	const auto media = state->media;
	if (!media || !media->loaded(true)) {
		return {};
	}
	if (const auto bytes = media->bytes(); !bytes.isEmpty()) {
		return bytes;
	}
	const auto document = media->owner();
	auto file = QFile(document->filepath(true));
	if (!file.open(QIODevice::ReadOnly)) {
		return {};
	}
	return file.readAll();
}

void AddTextPart(
		not_null<QHttpMultiPart*> multiPart,
		const QString &name,
		const QString &value) {
	auto part = QHttpPart();
	part.setHeader(
		QNetworkRequest::ContentDispositionHeader,
		u"form-data; name=\"%1\""_q.arg(name));
	part.setBody(value.toUtf8());
	multiPart->append(part);
}

[[nodiscard]] QString ExtractError(
		not_null<QNetworkReply*> reply,
		const QByteArray &body) {
	auto error = QJsonParseError();
	const auto document = QJsonDocument::fromJson(body, &error);
	if (error.error == QJsonParseError::NoError && document.isObject()) {
		const auto root = document.object();
		const auto message = root.value("error").toObject()
			.value("message").toString();
		if (!message.isEmpty()) {
			return message;
		}
		const auto errors = root.value("errors").toArray();
		if (!errors.isEmpty()) {
			const auto first = errors.at(0).toObject()
				.value("message").toString();
			if (!first.isEmpty()) {
				return first;
			}
		}
	}
	const auto code = reply->attribute(
		QNetworkRequest::HttpStatusCodeAttribute).toInt();
	const auto phrase = reply->errorString();
	return u"HTTP %1 (%2)"_q.arg(code).arg(phrase);
}

[[nodiscard]] QString ParseText(const QByteArray &body, bool gemini) {
	auto error = QJsonParseError();
	const auto document = QJsonDocument::fromJson(body, &error);
	if (error.error != QJsonParseError::NoError || !document.isObject()) {
		return {};
	}
	const auto root = document.object();
	if (!gemini) {
		return root.value("text").toString().trimmed();
	}
	const auto candidates = root.value("candidates").toArray();
	if (candidates.isEmpty()) {
		return {};
	}
	const auto parts = candidates.at(0).toObject()
		.value("content").toObject()
		.value("parts").toArray();
	auto result = QString();
	for (const auto &value : parts) {
		const auto part = value.toObject();
		if (part.value("thought").toBool()) {
			continue;
		}
		result += part.value("text").toString();
	}
	return result.trimmed();
}

void HandleFinished(QPointer<RequestState> state) {
	const auto stateRaw = state.data();
	if (!stateRaw) {
		return; // The request was cancelled.
	}
	const auto reply = stateRaw->reply.data();
	if (!reply) {
		return;
	}
	const auto body = reply->readAll();
	const auto success = (reply->error() == QNetworkReply::NoError);
	const auto text = success ? ParseText(body, stateRaw->gemini) : QString();
	const auto error = success ? QString() : ExtractError(reply, body);
	const auto done = stateRaw->done;
	const auto fail = stateRaw->fail;
	reply->deleteLater();
	stateRaw->reply = nullptr;
	Remove(stateRaw);
	if (!success) {
		fail(error);
	} else if (text.isEmpty()) {
		fail(u"empty result"_q);
	} else {
		done(text);
	}
}

void StartUpload(not_null<RequestState*> state) {
	const auto provider = AyuSettings::getInstance().aiTranscribeProvider();
	const auto document = state->media
		? state->media->owner().get()
		: nullptr;
	if (!document) {
		Fail(state, u"audio not found"_q);
		return;
	}
	state->audio = ReadAudioBytes(state);
	if (state->audio.isEmpty()) {
		Fail(state, u"audio not found"_q);
		return;
	} else if (qint64(state->audio.size()) > kMaxFileBytes) {
		Fail(state, u"audio file is too large"_q);
		return;
	}

	const auto round = document->isVideoMessage();
	const auto mime = round ? u"video/mp4"_q : u"audio/ogg"_q;
	const auto fileName = round ? u"video.mp4"_q : u"voice.ogg"_q;
	const auto language = CurrentLanguage();
	const auto prompt = CurrentPrompt();
	const auto model = CurrentModel();

	auto request = QNetworkRequest();
	request.setTransferTimeout(kUploadTimeoutMs);
	if (provider == Provider::Gemini) {
		if (qint64(state->audio.size()) > kMaxInlineBytes) {
			Fail(state, u"audio file is too large for Gemini"_q);
			return;
		}
		auto instruction = prompt.isEmpty()
			? u"Transcribe the audio verbatim in its original language. Output ONLY the transcription text without speaker labels, introductions, or commentary."_q
			: prompt;
		if (!language.isEmpty()) {
			instruction += u" The audio is spoken in \""_q
				+ language
				+ u"\"; transcribe it in that language."_q;
		}
		auto parts = QJsonArray();
		parts.append(QJsonObject{
			{ u"text"_q, instruction },
		});
		parts.append(QJsonObject{
			{
				u"inline_data"_q,
				QJsonObject{
					{ u"mime_type"_q, mime },
					{ u"data"_q, QString::fromLatin1(state->audio.toBase64()) },
				},
			},
		});
		const auto body = QJsonDocument(QJsonObject{
			{ u"contents"_q, QJsonArray{ QJsonObject{ { u"parts"_q, parts } } } },
			{ u"generationConfig"_q, QJsonObject{ { u"temperature"_q, 0 } } },
		}).toJson(QJsonDocument::Compact);
		const auto url = QUrl(
			u"https://generativelanguage.googleapis.com/v1beta/models/%1:generateContent"_q.arg(model));
		request.setUrl(url);
		request.setHeader(
			QNetworkRequest::ContentTypeHeader,
			u"application/json"_q);
		request.setRawHeader(
			"x-goog-api-key",
			CurrentApiKey().toUtf8());
		state->gemini = true;
		state->reply = Manager().post(request, body);
	} else {
		auto error = QString();
		auto url = QUrl();
		switch (provider) {
		case Provider::OpenAI:
			url = QUrl(u"https://api.openai.com/v1/audio/transcriptions"_q);
			request.setRawHeader(
				"Authorization",
				(u"Bearer " + CurrentApiKey()).toUtf8());
			break;
		case Provider::Groq:
			url = QUrl(u"https://api.groq.com/openai/v1/audio/transcriptions"_q);
			request.setRawHeader(
				"Authorization",
				(u"Bearer " + CurrentApiKey()).toUtf8());
			break;
		case Provider::Custom:
			url = ResolveUrl(
				AyuSettings::getInstance().aiTranscribeBaseUrl(),
				u"/audio/transcriptions"_q,
				&error);
			if (!url.isValid()) {
				Fail(state, error);
				return;
			}
			if (!CurrentApiKey().isEmpty()) {
				request.setRawHeader(
					"Authorization",
					(u"Bearer " + CurrentApiKey()).toUtf8());
			}
			break;
		default:
			Fail(state, u"unknown provider"_q);
			return;
		}
		request.setUrl(url);
		const auto multiPart = new QHttpMultiPart(
			QHttpMultiPart::FormDataType);
		AddTextPart(multiPart, u"model"_q, model);
		AddTextPart(multiPart, u"response_format"_q, u"json"_q);
		if (!language.isEmpty()) {
			AddTextPart(multiPart, u"language"_q, language);
		}
		if (!prompt.isEmpty()) {
			AddTextPart(multiPart, u"prompt"_q, prompt);
		}
		auto filePart = QHttpPart();
		filePart.setHeader(
			QNetworkRequest::ContentTypeHeader,
			mime);
		filePart.setHeader(
			QNetworkRequest::ContentDispositionHeader,
			u"form-data; name=\"file\"; filename=\"%1\""_q.arg(fileName));
		filePart.setBody(state->audio);
		multiPart->append(filePart);
		state->reply = Manager().post(request, multiPart);
		multiPart->setParent(state->reply);
	}

	const auto weak = QPointer<RequestState>(state.get());
	QObject::connect(state->reply.data(), &QNetworkReply::finished, [=] {
		HandleFinished(weak);
	});
}

void CheckLoaded(not_null<RequestState*> state) {
	if (state->media && state->media->loaded(true)) {
		state->downloadTimer.stop();
		state->loadLifetime.destroy();
		StartUpload(state);
	}
}

void DownloadFailed(not_null<RequestState*> state) {
	Fail(state, u"audio download failed"_q);
}

} // namespace

bool Enabled() {
	return AyuSettings::getInstance().aiTranscribeEnabled();
}

bool Configured() {
	const auto &settings = AyuSettings::getInstance();
	switch (settings.aiTranscribeProvider()) {
	case Provider::OpenAI:
	case Provider::Groq:
	case Provider::Gemini:
		return !CurrentApiKey().isEmpty();
	case Provider::Custom:
		return !Trimmed(settings.aiTranscribeBaseUrl()).isEmpty();
	}
	return false;
}

bool Active() {
	return Enabled();
}

QString DefaultModel(int provider) {
	switch (static_cast<Provider>(provider)) {
	case Provider::Groq:
		return u"whisper-large-v3"_q;
	case Provider::Gemini:
		return u"gemini-2.5-flash"_q;
	case Provider::OpenAI:
	case Provider::Custom:
		break;
	}
	return u"whisper-1"_q;
}

void Cancel(FullMsgId id) {
	auto &requests = Requests();
	if (const auto i = requests.find(id); i != requests.end()) {
		Remove(i->second.get());
	}
}

void CancelSession(Main::Session *session) {
	auto toRemove = std::vector<RequestState*>();
	for (const auto &[id, state] : Requests()) {
		if (state->session == session) {
			toRemove.push_back(state.get());
		}
	}
	for (const auto state : toRemove) {
		Remove(state);
	}
}

void Transcribe(
		not_null<HistoryItem*> item,
		Fn<void(const QString &text)> done,
		Fn<void(const QString &error)> fail) {
	const auto media = item->media();
	const auto document = media ? media->document() : nullptr;
	if (!document
		|| (!document->isVoiceMessage() && !document->isVideoMessage())) {
		fail(u"message has no audio"_q);
		return;
	} else if (!Configured()) {
		fail(u"AI transcription is not configured"_q);
		return;
	}

	const auto id = item->fullId();
	auto &requests = Requests();
	if (const auto i = requests.find(id); i != requests.end()) {
		return; // Already transcribing this message.
	}

	auto state = std::make_unique<RequestState>(
		id,
		&item->history()->session(),
		done,
		fail);
	const auto raw = state.get();
	state->media = document->createMediaView();

	Requests().emplace(id, std::move(state));
	if (raw->media->loaded(true)) {
		StartUpload(raw);
		return;
	}
	if (!document->loading()) {
		document->save(Data::FileOrigin(item->fullId()), QString());
	}
	document->owner().documentLoadProgress(
	) | rpl::filter([document](not_null<DocumentData*> loaded) {
		return (loaded == document);
	}) | rpl::on_next([=] {
		CheckLoaded(raw);
	}, raw->loadLifetime);
	raw->downloadTimer.setSingleShot(true);
	raw->downloadTimer.setInterval(kDownloadTimeoutMs);
	raw->downloadTimer.connect(
		&raw->downloadTimer,
		&QTimer::timeout,
		[=] { DownloadFailed(raw); });
	raw->downloadTimer.start();
}

} // namespace Ayu::AITranscribe
