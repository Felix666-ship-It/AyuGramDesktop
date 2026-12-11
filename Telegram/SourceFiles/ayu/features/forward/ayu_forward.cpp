// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/forward/ayu_forward.h"

#include "apiwrap.h"
#include "lang_auto.h"
#include "settings.h"
#include "ayu/features/forward/ayu_forward_rich.h"
#include "ayu/features/forward/ayu_sync.h"
#include "ayu/utils/telegram_helpers.h"
#include "base/random.h"
#include "base/unixtime.h"
#include "core/application.h"
#include "data/data_changes.h"
#include "data/data_document.h"
#include "data/data_peer.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "history/history_item.h"
#include "storage/localimageloader.h"
#include "storage/storage_account.h"
#include "storage/storage_media_prepare.h"
#include "styles/style_boxes.h"
#include "ui/chat/attach/attach_prepare.h"
#include "ui/text/text_utilities.h"
#include "window/window_peer_menu.h"
#include "window/window_session_controller.h"

#include <algorithm>
#include <mutex>
#include <set>

#include <QtCore/QDir>
#include <QtCore/QFile>

namespace AyuForward {

std::unordered_map<PeerId, std::shared_ptr<ForwardState>> forwardStates;

namespace {

std::atomic<AyuForward::ForwardMode> CurrentModeValue
	= AyuForward::ForwardMode::Default;

[[nodiscard]] std::mutex &ForwardStatesMutex() {
	static auto result = std::mutex();
	return result;
}

[[nodiscard]] std::shared_ptr<ForwardState> LookupForwardState(
		const PeerId &id) {
	const auto lock = std::lock_guard(ForwardStatesMutex());
	const auto i = forwardStates.find(id);
	return (i != forwardStates.end()) ? i->second : nullptr;
}

void StoreForwardState(
		const PeerId &id,
		std::shared_ptr<ForwardState> state) {
	const auto lock = std::lock_guard(ForwardStatesMutex());
	forwardStates[id] = std::move(state);
}

[[nodiscard]] QString ForwardedFilePath() {
	return cWorkingDir() + u"tdata/ayu_forwarded.txt"_q;
}

[[nodiscard]] QString ForwardedKey(not_null<const HistoryItem*> item) {
	const auto history = item->history();
	const auto userId = history->session().userId().bare;
	const auto peerId = history->peer->id.value;
	const auto groupId = item->groupId();
	if (!groupId.empty()) {
		return u"g:%1:%2:%3"_q
			.arg(userId)
			.arg(peerId)
			.arg(groupId.raw());
	}
	return u"m:%1:%2:%3"_q
		.arg(userId)
		.arg(peerId)
		.arg(item->fullId().msg.bare);
}

std::set<QString> &ForwardedMarks() {
	static auto result = std::set<QString>();
	return result;
}

bool &ForwardedMarksLoaded() {
	static auto result = false;
	return result;
}

void LoadForwardedMarks() {
	auto &loaded = ForwardedMarksLoaded();
	if (loaded) {
		return;
	}
	loaded = true;
	auto file = QFile(ForwardedFilePath());
	if (!file.open(QIODevice::ReadOnly)) {
		return;
	}
	const auto lines = QString::fromUtf8(file.readAll()).split(QChar('\n'));
	for (const auto &line : lines) {
		const auto key = line.trimmed();
		if (!key.isEmpty()) {
			ForwardedMarks().insert(key);
		}
	}
}

} // namespace

void SetForwardMode(ForwardMode mode) {
	CurrentModeValue.store(mode);
}

ForwardMode CurrentForwardMode() {
	return CurrentModeValue.load();
}

void ResetForwardMode() {
	CurrentModeValue.store(ForwardMode::Default);
}

void StartForward(
		not_null<Window::SessionController*> controller,
		MessageIdsList ids,
		ForwardMode mode,
		Fn<void()> onStarted) {
	SetForwardMode(mode);
	Window::ShowForwardMessagesBox(
		controller,
		std::move(ids),
		onStarted
			? std::move(onStarted)
			: Fn<void()>([] {}));
}

bool isForwarding(const PeerId &id) {
	if (!id.value) {
		return false;
	}
	const auto state = LookupForwardState(id);
	return state
		&& state->state.load() != ForwardState::State::Finished
		&& state->currentChunk.load() < state->totalChunks.load()
		&& !state->stopRequested
		&& ((state->totalChunks.load() && state->totalMessages.load())
			|| state->state.load() == ForwardState::State::Downloading);
}

void cancelForward(const PeerId &id, const Main::Session &session) {
	const auto state = LookupForwardState(id);
	if (state) {
		state->stopRequested = true;
		state->updateBottomBar(session, &id, ForwardState::State::Finished);
	}
}

std::pair<QString, QString> stateName(const PeerId &id) {
	const auto state = LookupForwardState(id);
	if (!state) {
		return std::make_pair(QString(), QString());
	}

	QString messagesString = tr::ayu_AyuForwardStatusSentCount(tr::now,
															   lt_count1,
															   QString::number(state->sentMessages.load()),
															   lt_count2,
															   QString::number(state->totalMessages.load())

	);

	QString chunkString = tr::ayu_AyuForwardStatusChunkCount(tr::now,
															 lt_count1,
															 QString::number(state->currentChunk.load() + 1),
															 lt_count2,
															 QString::number(state->totalChunks.load())

	);

	const auto partString = state->totalChunks.load() <= 1 ? messagesString : (messagesString + " • " + chunkString);

	QString status;

	if (state->state.load() == ForwardState::State::Preparing) {
		status = tr::ayu_AyuForwardStatusPreparing(tr::now);
	} else if (state->state.load() == ForwardState::State::Downloading) {
		return std::make_pair(tr::ayu_AyuForwardStatusLoadingMedia(tr::now), "");
	} else if (state->state.load() == ForwardState::State::Sending) {
		status = tr::ayu_AyuForwardStatusForwarding(tr::now);
	} else {
		// ForwardState::State::Finished
		status = tr::ayu_AyuForwardStatusFinished(tr::now);
	}


	return std::make_pair(status, partString);
}

void ForwardState::updateBottomBar(const Main::Session &session, const PeerId *peer, const State &st) {
	state.store(st);
	if (!peer) {
		return;
	}
	const auto peerCopy = *peer;
	const auto sessionPtr = &session;
	crl::on_main([sessionPtr, peerCopy]
	{
		if (const auto loaded = sessionPtr->data().peerLoaded(peerCopy)) {
			sessionPtr->changes().peerUpdated(
				not_null<PeerData*>(loaded),
				Data::PeerUpdate::Flag::Rights);
		}
	});
}

void MarkForwarded(not_null<const HistoryItem*> item) {
	const auto key = ForwardedKey(item);
	{
		const auto lock = std::lock_guard(ForwardStatesMutex());
		LoadForwardedMarks();
		auto &marks = ForwardedMarks();
		if (!marks.insert(key).second) {
			return;
		}
		QDir().mkpath(cWorkingDir() + u"tdata"_q);
		auto file = QFile(ForwardedFilePath());
		if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
			file.write(key.toUtf8());
			file.write("\n", 1);
		}
	}
	const auto fullId = item->fullId();
	const auto owner = &item->history()->owner();
	crl::on_main([owner, fullId] {
		if (const auto target = owner->message(fullId)) {
			owner->requestItemViewRefresh(target);
			owner->requestItemResize(target);
		}
	});
}

bool IsForwarded(not_null<const HistoryItem*> item) {
	const auto lock = std::lock_guard(ForwardStatesMutex());
	LoadForwardedMarks();
	const auto &marks = ForwardedMarks();
	return marks.find(ForwardedKey(item)) != marks.end();
}

namespace {

[[nodiscard]] int GroupEndIndex(
		const std::vector<not_null<HistoryItem*>> &items,
		int index) {
	const auto groupId = items[index]->groupId();
	if (groupId.empty()) {
		return index + 1;
	}
	const auto peer = items[index]->fullId().peer;
	auto end = index + 1;
	while (end < int(items.size())
		&& items[end]->fullId().peer == peer
		&& items[end]->groupId() == groupId) {
		++end;
	}
	return end;
}

[[nodiscard]] TextWithEntities CombineGroupText(
		const std::vector<not_null<HistoryItem*>> &items,
		int from,
		int till) {
	auto result = TextWithEntities();
	for (auto i = from; i != till; ++i) {
		const auto &text = items[i]->originalText();
		if (text.text.isEmpty()) {
			continue;
		}
		if (!result.text.isEmpty()) {
			result.append(QChar('\n'));
		}
		result.append(text);
	}
	return result;
}

[[nodiscard]] std::vector<not_null<HistoryItem*>> SortedByConversation(
		const std::vector<not_null<HistoryItem*>> &items) {
	auto result = items;
	// Group by session first, then keep the original conversation order by
	// message id. Album members share adjacent ids, so a group stays
	// contiguous without ever being ordered by the random group id.
	std::stable_sort(
		result.begin(),
		result.end(),
		[](not_null<HistoryItem*> left, not_null<HistoryItem*> right) {
			const auto &l = left->fullId();
			const auto &r = right->fullId();
			return (l.peer.value != r.peer.value)
				? (l.peer.value < r.peer.value)
				: (l.msg.bare < r.msg.bare);
		});
	return result;
}

} // namespace

static Ui::PreparedList prepareMedia(not_null<Main::Session*> session,
									 const std::vector<not_null<HistoryItem*>> &items,
									 int &i,
									 std::vector<not_null<Data::Media*>> &groupMedia,
									 const AyuSync::DocumentPaths &documentPaths) {
	auto list = Ui::PreparedList();
	const auto append = [&](not_null<Data::Media*> media)
	{
		auto path = QString();
		const auto document = media->document();
		if (document) {
			const auto j = documentPaths.find(document);
			if (j != documentPaths.end()) {
				path = j->second;
			}
		} else if (const auto photo = media->photo()) {
			path = AyuSync::filePath(session, photo);
		}
		auto prepared = Ui::PreparedFile(path);
		if (prepared.path.isEmpty()) {
			return;
		}
		if (document) {
			prepared.displayName = AyuSync::documentFileName(document);
		}
		Storage::PrepareDetails(prepared, st::sendMediaPreviewSize, PhotoSideLimit());
		groupMedia.emplace_back(media);
		list.files.emplace_back(std::move(prepared));
	};

	const auto startItem = items[i];
	const auto media = startItem->media();
	const auto groupId = startItem->groupId();

	append(media);

	if (groupId.empty()) {
		return list;
	}
	const auto peer = startItem->fullId().peer;

	for (int k = i + 1; k < items.size(); ++k) {
		const auto nextItem = items[k];
		if (nextItem->fullId().peer != peer
			|| nextItem->groupId() != groupId) {
			break;
		}
		if (const auto nextMedia = nextItem->media()) {
			append(nextMedia);
			i = k;
		}
	}
	return list;
}

void sendMedia(
	not_null<Main::Session*> session,
	const std::shared_ptr<Ui::PreparedBundle> &bundle,
	not_null<Data::Media*> primaryMedia,
	Api::MessageToSend &&message,
	bool sendImagesAsPhotos) {
	if (const auto document = primaryMedia->document(); document && document->sticker()) {
		AyuSync::sendStickerSync(session, std::move(message), document);
		return;
	}

	auto mediaType = [&]
	{
		if (const auto document = primaryMedia->document()) {
			if (document->isVoiceMessage()) {
				return SendMediaType::Audio;
			} else if (document->isVideoMessage()) {
				return SendMediaType::Round;
			} else if (document->isVideoFile() || document->isGifv()) {
				// to send video as video need to pass it as 'photo'
				// ref: `void HistoryWidget::sendingFilesConfirmed`
				return SendMediaType::Photo;
			}
			return SendMediaType::File;
		}
		return SendMediaType::Photo;
	}();

	if (mediaType == SendMediaType::Round || mediaType == SendMediaType::Audio) {
		const auto path = bundle->groups.front().list.files.front().path;

		QFile file(path);
		auto failed = false;
		if (!file.open(QIODevice::ReadOnly)) {
			LOG(("failed to open file for forward with reason: %1").arg(file.errorString()));
			failed = true;
		}
		auto data = file.readAll();

		if (!failed && data.size()) {
			file.close();
			AyuSync::sendVoiceSync(session,
								   data,
								   primaryMedia->document()->duration(),
								   mediaType == SendMediaType::Round,
								   std::move(message));
			return;
		}
		// at least try to send it as squared-video
	}

	// workaround for media albums consisting of video and photos
	if (sendImagesAsPhotos) {
		mediaType = SendMediaType::Photo;
	}

	auto caption = std::move(message.textWithTags);
	auto firstGroup = true;
	for (auto &group : bundle->groups) {
		AyuSync::sendDocumentSync(
			session,
			group,
			mediaType,
			firstGroup ? std::move(caption) : TextWithTags(),
			message.action);
		firstGroup = false;
	}
}

bool isAyuForwardNeeded(const std::vector<not_null<HistoryItem*>> &items) {
	const auto needAyuForward = [&](const auto &item)
	{
		return isAyuForwardNeeded(item);
	};
	return std::ranges::any_of(items, needAyuForward);
}

bool isAyuForwardNeeded(not_null<HistoryItem*> item) {
	if (item->isDeleted() || item->isAyuNoForwards() || (item->media() && item->media()->ttlSeconds())) {
		return true;
	}
	return false;
}

bool isFullAyuForwardNeeded(not_null<HistoryItem*> item) {
	return item->from()->isAyuNoForwards() || item->history()->peer->isAyuNoForwards();
}

struct ForwardChunk
{
	bool isAyuForwardNeeded;
	std::vector<not_null<HistoryItem*>> items;
};

void intelligentForward(
	not_null<Main::Session*> session,
	const Api::SendAction &action,
	const Data::ResolvedForwardDraft &draft) {
	const auto history = action.history;
	const auto topicRootId = action.replyTo.topicRootId;
	const auto monoforumPeerId = action.replyTo.monoforumPeerId;
	crl::on_main([=]
	{
		history->setForwardDraft(topicRootId, monoforumPeerId, {});
	});

	const auto items = SortedByConversation(draft.items);
	if (items.empty()) {
		return;
	}
	const auto peer = history->peer;

	auto chunks = std::vector<ForwardChunk>();
	auto currentArray = std::vector<not_null<HistoryItem*>>();

	auto currentChunk = ForwardChunk({
		.isAyuForwardNeeded = isAyuForwardNeeded(items[0]),
		.items = currentArray
	});

	for (const auto &item : items) {
		if (isAyuForwardNeeded(item) != currentChunk.isAyuForwardNeeded) {
			currentChunk.items = currentArray;
			chunks.push_back(currentChunk);

			currentArray = std::vector<not_null<HistoryItem*>>();

			currentChunk = ForwardChunk({
				.isAyuForwardNeeded = isAyuForwardNeeded(item),
				.items = currentArray
			});
		}
		currentArray.push_back(item);
	}

	currentChunk.items = currentArray;
	chunks.push_back(currentChunk);

	auto state = std::make_shared<ForwardState>(chunks.size());
	StoreForwardState(peer->id, state);


	for (const auto &chunk : chunks) {
		if (chunk.isAyuForwardNeeded) {
			forwardMessages(session, action, true, Data::ResolvedForwardDraft(chunk.items));
		} else {
			state->totalMessages.store(int(chunk.items.size()));
			state->sentMessages.store(0);
			state->updateBottomBar(*session, &peer->id, ForwardState::State::Sending);

			AyuSync::forwardMessagesSync(session, chunk.items, action, draft.options);

			state->sentMessages.store(state->totalMessages.load());

			state->updateBottomBar(*session, &peer->id, ForwardState::State::Finished);
		}
		state->currentChunk++;
	}

	state->updateBottomBar(*session, &peer->id, ForwardState::State::Finished);
}

void forwardMessages(
	not_null<Main::Session*> session,
	const Api::SendAction &action,
	bool forwardState,
	const Data::ResolvedForwardDraft &draft) {
	const auto items = SortedByConversation(draft.items);
	const auto history = action.history;
	const auto peer = history->peer;

	const auto topicRootId = action.replyTo.topicRootId;
	const auto monoforumPeerId = action.replyTo.monoforumPeerId;
	crl::on_main([=]
	{
		history->setForwardDraft(topicRootId, monoforumPeerId, {});
	});

	std::shared_ptr<ForwardState> state;

	if (forwardState) {
		if (const auto existing = LookupForwardState(peer->id)) {
			state = std::make_shared<ForwardState>(*existing);
		} else {
			state = std::make_shared<ForwardState>(1);
		}
	} else {
		state = std::make_shared<ForwardState>(1);
	}

	StoreForwardState(peer->id, state);

	std::unordered_map<uint64, uint64> groupIds;

	std::vector<not_null<HistoryItem*>> toBeDownloaded;

	for (const auto item : items) {
		if (mediaDownloadable(item->media())) {
			toBeDownloaded.push_back(item);
		}

		if (item->groupId()) {
			const auto currentId = groupIds.find(item->groupId().value);

			if (currentId == groupIds.end()) {
				groupIds[item->groupId().value] = base::RandomValue<uint64>();
			}
		}
	}
	state->totalMessages.store(int(items.size()));
	auto documentPaths = AyuSync::DocumentPaths();
	if (!toBeDownloaded.empty()) {
		state->state.store(ForwardState::State::Downloading);
		state->updateBottomBar(*session, &peer->id, ForwardState::State::Downloading);
		documentPaths = AyuSync::loadDocuments(
			session,
			toBeDownloaded,
			[state] { return state->stopRequested.load(); });
	}
	if (state->stopRequested) {
		state->updateBottomBar(*session, &peer->id, ForwardState::State::Finished);
		return;
	}

	state->sentMessages.store(0);
	state->updateBottomBar(*session, &peer->id, ForwardState::State::Sending);

	for (int i = 0; i < items.size(); i++) {
		const auto item = items[i];

		if (state->stopRequested) {
			state->updateBottomBar(*session, &peer->id, ForwardState::State::Finished);
			return;
		}
		const auto updateProgress = gsl::finally([&] {
			if (state->stopRequested) {
				return;
			}
			state->sentMessages.store(i + 1);
			state->updateBottomBar(
				*session,
				&peer->id,
				ForwardState::State::Sending);
		});

		if (item->richPage()) {
			state->updateBottomBar(*session, &peer->id, ForwardState::State::Downloading);

			const auto sent = forwardRichMessage(session, item->fullId(), action, [state]
			{
				return state->stopRequested.load();
			});

			if (state->stopRequested) {
				state->updateBottomBar(*session, &peer->id, ForwardState::State::Finished);
				return;
			}

			state->updateBottomBar(*session, &peer->id, ForwardState::State::Sending);

			if (sent) {
				continue;
			}
		}

		const auto groupStart = i;
		const auto groupEnd = GroupEndIndex(items, i);
		auto extractedText = TextWithTags();
		if (groupEnd > i + 1) {
			const auto combined = CombineGroupText(items, i, groupEnd);
			extractedText.text = combined.text;
			extractedText.tags = TextUtilities::ConvertEntitiesToTextTags(
				combined.entities);
		} else {
			extractedText = extractText(item);
		}
		if (extractedText.empty() && !mediaDownloadable(item->media())) {
			continue;
		}

		auto message = Api::MessageToSend(action);
		message.action.options.invertCaption = item->invertMedia();
		message.action.options.scheduled = 0;
		message.action.options.suggest = {};
		message.action.options.effectId = 0;
		message.action.replaceMediaOf = 0;

		if (draft.options != Data::ForwardOptions::NoNamesAndCaptions) {
			message.textWithTags = extractedText;
		}

		if (!mediaDownloadable(item->media())) {
			AyuSync::sendMessageSync(session, std::move(message));
		} else if (const auto media = item->media()) {
			if (media->poll()) {
				AyuSync::sendMessageSync(session, std::move(message));
				continue;
			}

			std::vector<not_null<Data::Media*>> groupMedia;
			auto preparedMedia = prepareMedia(
				session,
				items,
				i,
				groupMedia,
				documentPaths);

			// remove not finished files
			for (auto j = int(preparedMedia.files.size()); j != 0;) {
				--j;
				const auto &file = preparedMedia.files[j];

				const auto fileInfo = QFileInfo(file.path);
				const auto photo = groupMedia[j]->photo();
				const auto document = groupMedia[j]->document();
				const auto incompletePhoto = photo
					&& (!fileInfo.isFile()
						|| fileInfo.size()
							< photo->imageByteSize(Data::PhotoSize::Large));
				const auto incompleteDocument = document
					&& (!fileInfo.isFile()
						|| fileInfo.size() != document->size);
				if (incompletePhoto || incompleteDocument) {
					preparedMedia.files.erase(preparedMedia.files.begin() + j);
					groupMedia.erase(groupMedia.begin() + j);
				}
			}

			if (preparedMedia.files.empty()) {
				if (!message.textWithTags.empty()) {
					AyuSync::sendMessageSync(session, std::move(message));
				}
				i = groupEnd - 1;
				continue;
			}

			auto way = Ui::SendFilesWay();
			way.setGroupFiles(true);
			way.setSendImagesAsPhotos(false);
			for (const auto &groupItem : groupMedia) {
				if (groupItem->photo()) {
					way.setSendImagesAsPhotos(true);
					break;
				}
			}

			auto groups = Ui::DivideByGroups(
				std::move(preparedMedia),
				way,
				peer->slowmodeApplied());

			auto bundle = Ui::PrepareFilesBundle(
				std::move(groups),
				way,
				false);
			sendMedia(
				session,
				bundle,
				groupMedia.front(),
				std::move(message),
				way.sendImagesAsPhotos());
			i = groupEnd - 1;
		}
		for (auto m = groupStart; m != groupEnd; ++m) {
			MarkForwarded(items[m]);
		}
		// if there are grouped messages
		// the whole group is handled at once, so skip its other members
	}
	state->updateBottomBar(*session, &peer->id, ForwardState::State::Finished);
}

} // namespace AyuForward
