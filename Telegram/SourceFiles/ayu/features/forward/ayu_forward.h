// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include "base/basic_types.h"
#include "data/data_types.h"
#include "history/history.h"
#include "main/main_session.h"

#include <atomic>

namespace Window {
class SessionController;
} // namespace Window

namespace AyuForward {

enum class ForwardMode {
	Default,
	Native,
	AutoDownload,
};

void SetForwardMode(ForwardMode mode);
[[nodiscard]] ForwardMode CurrentForwardMode();
void ResetForwardMode();
void StartForward(
	not_null<Window::SessionController*> controller,
	MessageIdsList ids,
	ForwardMode mode,
	Fn<void()> onStarted = nullptr);

bool isForwarding(const PeerId &id);
void cancelForward(const PeerId &id, const Main::Session &session);
std::pair<QString, QString> stateName(const PeerId &id);

class ForwardState
{
public:
	enum class State
	{
		Preparing,
		Downloading,
		Sending,
		Finished
	};

	explicit ForwardState(int totalChunks)
	: totalChunks(totalChunks) {
	}

	ForwardState(const ForwardState &other)
	: totalChunks(other.totalChunks.load())
	, currentChunk(other.currentChunk.load())
	, totalMessages(other.totalMessages.load())
	, sentMessages(other.sentMessages.load())
	, state(other.state.load())
	, stopRequested(other.stopRequested.load()) {
	}

	void updateBottomBar(const Main::Session &session, const PeerId *peer, const State &st);

	std::atomic<int> totalChunks = 0;
	std::atomic<int> currentChunk = 0;
	std::atomic<int> totalMessages = 0;
	std::atomic<int> sentMessages = 0;

	std::atomic<State> state = State::Preparing;
	std::atomic<bool> stopRequested = false;

};

bool isAyuForwardNeeded(const std::vector<not_null<HistoryItem*>> &items);
bool isAyuForwardNeeded(not_null<HistoryItem*> item);
bool isFullAyuForwardNeeded(not_null<HistoryItem*> item);
void MarkForwarded(not_null<const HistoryItem*> item);
[[nodiscard]] bool IsForwarded(not_null<const HistoryItem*> item);
void intelligentForward(
	not_null<Main::Session*> session,
	const Api::SendAction &action,
	const Data::ResolvedForwardDraft &draft);
void forwardMessages(
	not_null<Main::Session*> session,
	const Api::SendAction &action,
	bool forwardState,
	const Data::ResolvedForwardDraft &draft);

}
