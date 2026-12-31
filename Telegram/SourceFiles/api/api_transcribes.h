/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "data/data_transcription_unit.h"
#include "mtproto/sender.h"
#include "spellcheck/spellcheck_types.h"

class ApiWrap;
class History;
struct HistoryTranscription;
struct HistoryMessageTranscription;

namespace Main {
class Session;
} // namespace Main

namespace Speech {
class Transcriber;
enum class TranscriptionResult : uchar;
} // namespace Speech

// AyuGram: AI voice message transcription (like entinyGram on Android),
// implemented at the end of api_transcribes.cpp.
namespace Ayu::AITranscribe {

// Whether the user enabled AI transcription of voice messages.
[[nodiscard]] bool Enabled();

// Whether the current provider settings are sufficient to make requests.
[[nodiscard]] bool Configured();

// Whether the transcription button should be unlocked for this user:
// AI transcription works without Telegram Premium.
[[nodiscard]] bool Active();

// The model name used when the user hasn't chosen one for this provider.
[[nodiscard]] QString DefaultModel(int provider);

// Cancels a pending transcription (if any) for this message.
void Cancel(FullMsgId id);

// Cancels all pending transcriptions of a session (on its destruction).
void CancelSession(Main::Session *session);

// Starts an AI transcription of a voice or round video message.
// Both callbacks are invoked on the main thread.
void Transcribe(
	not_null<HistoryItem*> item,
	Fn<void(const QString &text)> done,
	Fn<void(const QString &error)> fail);

} // namespace Ayu::AITranscribe

namespace Api {

struct SendAction;

struct SummaryEntry {
	TextWithEntities result;
	LanguageId languageId;
	bool shown = false;
	bool loading = false;
	bool premiumRequired = false;
	mtpRequestId requestId = 0;
};

class Transcribes final {
public:
	explicit Transcribes(not_null<ApiWrap*> api);
	~Transcribes();

	using Unit = Data::TranscriptionUnit;
	struct Entry {
		QString result;
		std::vector<Unit> units;
		uint64 transcriptionId = 0;
		bool shown = false;
		bool failed = false;
		bool toolong = false;
		bool pending = false;
		bool roundview = false;
		bool round = false;
		bool local = false;
		bool unrecognized = false;
		bool saved = false;
		bool searched = false;
		mtpRequestId requestId = 0;
	};

	void toggle(not_null<HistoryItem*> item);
	[[nodiscard]] const Entry &entry(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool savedShown(not_null<HistoryItem*> item);
	void markSearched(not_null<HistoryItem*> item);
	void collapseSaved(not_null<History*> history);
	[[nodiscard]] bool onDevice(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool ayuTranscribeActive() const;

	void toggleSummary(not_null<HistoryItem*> item);
	[[nodiscard]] const SummaryEntry &summary(
			not_null<const HistoryItem*> item) const;
	void checkSummaryToTranslate(FullMsgId id);

	void apply(const MTPDupdateTranscribedAudio &update);

	void whenSent(
			rpl::producer<HistoryTranscription> transcription,
			const SendAction &action,
			Fn<void(HistoryTranscription)> send);

	[[nodiscard]] bool freeFor(not_null<HistoryItem*> item) const;
	[[nodiscard]] bool isRated(not_null<HistoryItem*> item) const;
	void rate(not_null<HistoryItem*> item, bool isGood);

	[[nodiscard]] bool trialsSupport();
	[[nodiscard]] TimeId trialsRefreshAt();
	[[nodiscard]] int trialsCount();
	[[nodiscard]] crl::time trialsMaxLengthMs() const;

private:
	void load(not_null<HistoryItem*> item);
	void transcribeLocally(not_null<HistoryItem*> item);
	void aiTranscribe(not_null<HistoryItem*> item);
	void localFinished(FullMsgId id, Speech::TranscriptionResult result);
	void setOnDevice(bool onDevice);
	void retireSaved(FullMsgId id);
	void forget(FullMsgId id);
	void requestResize(FullMsgId id);
	void summarize(not_null<HistoryItem*> item);

	const not_null<Main::Session*> _session;
	MTP::Sender _api;

	int _trialsCount = -1;
	std::optional<bool> _trialsSupport;
	TimeId _trialsRefreshAt = -1;

	base::flat_map<FullMsgId, Entry> _map;
	base::flat_map<uint64, FullMsgId> _ids;
	std::unique_ptr<Speech::Transcriber> _local;
	FullMsgId _localId;
	bool _onDevice = false;

	base::flat_map<FullMsgId, SummaryEntry> _summaries;

	base::flat_map<uint64, rpl::lifetime> _sending;
	uint64 _sendingId = 0;

};

[[nodiscard]] std::vector<Data::TranscriptionUnit> TranscriptionUnits(
	const QString &text,
	const MTPVector<MTPTranscriptionTimestamp> *timestamps);

[[nodiscard]] Data::TranscriptionUnit AppendTranscriptionUnit(
	QString &text,
	const QString &unit,
	float64 start,
	float64 end);

[[nodiscard]] MTPVector<MTPTranscriptionTimestamp> TranscriptionTimestamps(
	const HistoryMessageTranscription *saved);
[[nodiscard]] bool IsTranscriptionError(const QString &type);
void ClearSentTranscription(not_null<HistoryItem*> item);

} // namespace Api
