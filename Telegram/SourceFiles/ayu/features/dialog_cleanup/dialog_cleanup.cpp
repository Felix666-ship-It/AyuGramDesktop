// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/features/dialog_cleanup/dialog_cleanup.h"

#include "api/api_blocked_peers.h"
#include "apiwrap.h"
#include "base/timer.h"
#include "boxes/peer_list_box.h"
#include "boxes/peer_list_controllers.h"
#include "data/data_channel.h"
#include "data/data_chat.h"
#include "data/data_chat_filters.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "lang/lang_keys.h"
#include "main/main_session.h"
#include "settings/settings_common.h"
#include "styles/style_boxes.h"
#include "styles/style_settings.h"
#include "ui/boxes/confirm_box.h"
#include "ui/widgets/buttons.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_session_controller.h"

#include <QtCore/QPointer>

#include <memory>
#include <algorithm>
#include <vector>

namespace AyuFeatures::DialogCleanup {
namespace {

[[nodiscard]] bool IsGroupOrChannel(not_null<PeerData*> peer) {
	return peer->isChat() || peer->isMegagroup() || peer->isChannel();
}

[[nodiscard]] bool IsCreated(not_null<PeerData*> peer) {
	if (const auto chat = peer->asChat()) {
		return chat->amCreator();
	} else if (const auto channel = peer->asChannel()) {
		return channel->amCreator();
	}
	return false;
}

[[nodiscard]] bool IsInaccessible(not_null<PeerData*> peer) {
	if (const auto user = peer->asUser()) {
		return user->isInaccessible() || peer->isBlocked();
	} else if (const auto chat = peer->asChat()) {
		return !chat->amIn() || chat->isDeactivated();
	} else if (const auto channel = peer->asChannel()) {
		return !channel->amIn() || peer->isBlocked();
	}
	return false;
}

[[nodiscard]] Group GroupOf(not_null<PeerData*> peer) {
	if (IsInaccessible(peer)) {
		return Group::Inaccessible;
	} else if (IsCreated(peer)) {
		return Group::Created;
	}
	return Group::Normal;
}

[[nodiscard]] QString GroupTitle(Group group) {
	switch (group) {
	case Group::Normal: return u"普通"_q;
	case Group::Created: return u"我创建的"_q;
	case Group::Inaccessible: return u"无法访问"_q;
	}
	return QString();
}

[[nodiscard]] Group NextGroup(Group group) {
	switch (group) {
	case Group::Normal: return Group::Created;
	case Group::Created: return Group::Inaccessible;
	case Group::Inaccessible: return Group::Normal;
	}
	return Group::Normal;
}

void RemovePeerFromAllFolders(
		not_null<Main::Session*> session,
		not_null<History*> history) {
	auto &filters = session->data().chatsFilters();
	const auto list = filters.list();
	for (const auto &filter : list) {
		auto always = filter.always();
		auto pinned = filter.pinned();
		auto never = filter.never();
		always.erase(history);
		std::erase_if(pinned, [&](not_null<History*> item) {
			return item.get() == history.get();
		});
		never.insert(history);
		auto updated = Data::ChatFilter(
			filter.id(),
			filter.title(),
			filter.iconEmoji(),
			filter.colorIndex(),
			filter.flags(),
			std::move(always),
			std::move(pinned),
			std::move(never));
		filters.set(updated);
		session->api().request(MTPmessages_UpdateDialogFilter(
			MTP_flags(MTPmessages_UpdateDialogFilter::Flag::f_filter),
			MTP_int(updated.id()),
			updated.tl()
		)).send();
	}
}

void ProcessPeer(
		not_null<Main::Session*> session,
		not_null<PeerData*> peer,
		bool dissolve) {
	const auto api = &session->api();
	if (const auto user = peer->asUser()) {
		if (user->isBot()) {
			api->blockedPeers().block(peer);
			api->deleteConversation(peer, true);
			RemovePeerFromAllFolders(session, session->data().history(peer));
		} else {
			api->deleteConversation(peer, true);
		}
		return;
	} else if (const auto chat = peer->asChat()) {
		if (chat->amCreator()) {
			if (dissolve) {
				api->request(MTPmessages_DeleteChat(
					chat->inputChat()
				)).send();
			}
			return;
		}
		api->deleteConversation(peer, false);
		return;
	} else if (const auto channel = peer->asChannel()) {
		if (channel->amCreator()) {
			if (dissolve) {
				api->deleteConversation(peer, true);
			}
			return;
		}
		api->leaveChannel(channel);
	}
}

struct RunState {
	RunState(
		not_null<Main::Session*> session,
		std::vector<not_null<PeerData*>> peers,
		bool dissolve)
	: session(session)
	, peers(std::move(peers))
	, dissolve(dissolve) {
	}

	not_null<Main::Session*> session;
	std::vector<not_null<PeerData*>> peers;
	bool dissolve = false;
	base::Timer timer;
	std::size_t index = 0;
};

void RunNext(std::shared_ptr<RunState> state) {
	if (state->index >= state->peers.size()) {
		return;
	}
	ProcessPeer(
		state->session,
		state->peers[state->index],
		state->dissolve);
	++state->index;
	if (state->index < state->peers.size()) {
		state->timer.callOnce(crl::time(400));
	}
}

void ExecuteSelected(
		not_null<Window::SessionController*> controller,
		std::vector<not_null<PeerData*>> peers,
		bool dissolve) {
	auto state = std::make_shared<RunState>(
		&controller->session(),
		std::move(peers),
		dissolve);
	state->timer.setCallback([state] { RunNext(state); });
	RunNext(state);
}

void RunAction(
		not_null<Window::SessionController*> controller,
		not_null<PeerListBox*> box,
		bool dissolve) {
	const auto peers = box->collectSelectedRows();
	if (peers.empty()) {
		box->showToast(u"请先勾选要处理的聊天"_q);
		return;
	}
	const auto count = int(peers.size());
	const auto text = (dissolve
		? u"将处理选中的 "_q + QString::number(count)
			+ u" 个聊天（我创建的将解散，个人为双方删除，机器人为停用屏蔽并移出文件夹），是否继续？"_q
		: u"将退出选中的 "_q + QString::number(count)
			+ u" 个聊天（我创建的无法直接退出，个人为双方删除，机器人为停用屏蔽并移出文件夹），是否继续？"_q);
	const auto weakController = base::make_weak(controller.get());
	const auto weakBox = QPointer<PeerListBox>(box.get());
	const auto confirmHolder =
		std::make_shared<QPointer<Ui::BoxContent>>();
	auto confirm = Ui::MakeConfirmBox({
		.text = text,
		.confirmed = [=] {
			if (const auto strongController = weakController.get()) {
				ExecuteSelected(
					not_null<Window::SessionController*>(strongController),
					peers,
					dissolve);
			}
			if (const auto confirmBox = *confirmHolder) {
				confirmBox->closeBox();
			}
			if (weakBox) {
				weakBox->closeBox();
			}
		},
		.confirmText = tr::lng_box_ok(tr::now),
	});
	*confirmHolder = confirm.data();
	controller->show(std::move(confirm));
}

class Controller final : public ChatsListBoxController {
public:
	Controller(
		not_null<Window::SessionController*> controller,
		Group group,
		std::vector<PeerId> selected)
	: ChatsListBoxController(not_null<Main::Session*>(&controller->session()))
	, _controller(controller)
	, _group(group)
	, _selected(std::move(selected)) {
	}

	Main::Session &session() const override {
		return _controller->session();
	}

	void rowClicked(not_null<PeerListRow*> row) override {
		delegate()->peerListSetRowChecked(row, !row->checked());
	}

protected:
	void prepareViewHook() override {
		if (!_selected.empty()) {
			auto peers = std::vector<not_null<PeerData*>>();
			for (const auto &id : _selected) {
				if (const auto peer = session().data().peerLoaded(id)) {
					peers.push_back(not_null<PeerData*>(peer));
				}
			}
			if (!peers.empty()) {
				delegate()->peerListAddSelectedPeers(peers);
			}
		}
		const auto box = static_cast<PeerListBox*>(delegate().get());
		const auto buildToolbar = [=]() {
			auto toolbar = object_ptr<Ui::VerticalLayout>((QWidget*)nullptr);
			const auto raw = toolbar.data();
			const auto add = [&](const QString &title, Fn<void()> callback) {
				const auto button = Settings::AddButtonWithLabel(
					not_null<Ui::VerticalLayout*>(raw),
					rpl::single(title),
					rpl::single(QString()),
					st::settingsButtonNoIcon);
				button->setClickedCallback(std::move(callback));
			};
			add(u"一键全选群组与频道"_q, [=] {
				SelectAll(box);
			});
			add(u"一键取消全选"_q, [=] {
				ClearAll(box);
			});
			add(u"一键识别无法访问的聊天"_q, [=] {
				RecognizeInaccessible();
			});
			add(u"分组："_q + GroupTitle(_group) + u"（点击切换）"_q, [=] {
				SwitchGroup();
			});
			return toolbar;
		};
		// Shown when not searching; the search variant below is shown when
		// the search field is active, so the toolbar is always reachable.
		delegate()->peerListSetAboveWidget(buildToolbar());
		delegate()->peerListSetAboveSearchWidget(buildToolbar());
	}

	std::unique_ptr<ChatsListBoxController::Row> createRow(
			not_null<History*> history) override {
		const auto peer = history->peer;
		// Show only real dialogs (main list or archive). Contacts without
		// a chat live in contactsNoChatsList and cannot be removed by
		// deleting a conversation, so keep them out of this cleanup list.
		if (!history->inChatList() && !history->folder()) {
			return nullptr;
		}
		if (_group != Group::Inaccessible && !IsGroupOrChannel(peer)) {
			return nullptr;
		}
		if (GroupOf(peer) != _group) {
			return nullptr;
		}
		return std::make_unique<Row>(history);
	}

private:
	void ToggleRows(
			PeerListBox *box,
			bool selectAll,
			bool onlyGroupOrChannel) {
		const auto apply = [&](not_null<PeerListRow*> row) {
			const auto peer = row->peer();
			if (!selectAll) {
				delegate()->peerListSetRowChecked(row, false);
				return;
			}
			if (onlyGroupOrChannel && !IsGroupOrChannel(peer)) {
				return;
			}
			delegate()->peerListSetRowChecked(row, true);
		};
		const auto full = delegate()->peerListFullRowsCount();
		for (auto i = 0; i != full; ++i) {
			apply(delegate()->peerListRowAt(i));
		}
		const auto search = delegate()->peerListSearchRowsCount();
		for (auto i = 0; i != search; ++i) {
			apply(delegate()->peerListSearchRowAt(i));
		}
	}

	void SelectAll(PeerListBox *box) {
		if (!box) {
			return;
		}
		if (_group == Group::Created) {
			box->showToast(u"我创建的不会自动勾选，请手动选择"_q);
			return;
		}
		ToggleRows(box, true, _group != Group::Inaccessible);
		if (_group == Group::Normal) {
			box->showToast(u"已全选普通群组与频道"_q);
		} else {
			box->showToast(u"已全选无法访问的聊天"_q);
		}
	}

	void ClearAll(PeerListBox *box) {
		if (!box) {
			return;
		}
		ShowDialogCleanupBox(_controller, _group, {});
		box->closeBox();
	}

	void RecognizeInaccessible() {
		const auto &all = session().data().chatsList()->indexed()->all();
		auto count = 0;
		for (const auto &row : all) {
			if (const auto history = row->history()) {
				if (IsInaccessible(history->peer)) {
					++count;
				}
			}
		}
		if (const auto box = static_cast<PeerListBox*>(delegate().get())) {
			box->showToast(
				u"发现 "_q + QString::number(count)
					+ u" 个无法访问的聊天，已切换到「无法访问」分组"_q);
		}
		SwitchGroup(Group::Inaccessible);
	}

	void SwitchGroup(Group next) {
		auto selected = std::vector<PeerId>();
		if (const auto box = static_cast<PeerListBox*>(delegate().get())) {
			for (const auto &peer : box->collectSelectedRows()) {
				selected.push_back(peer->id);
			}
			ShowDialogCleanupBox(_controller, next, std::move(selected));
			box->closeBox();
		}
	}

	void SwitchGroup() {
		SwitchGroup(NextGroup(_group));
	}

	const not_null<Window::SessionController*> _controller;
	const Group _group = Group::Normal;
	std::vector<PeerId> _selected;

};

class DialogCleanupBox final : public PeerListBox {
public:
	DialogCleanupBox(
		QWidget *parent,
		not_null<Window::SessionController*> controller,
		Group group,
		std::vector<PeerId> selected)
	: PeerListBox(
		parent,
		std::make_unique<Controller>(
			controller,
			group,
			std::move(selected)),
		[=](not_null<PeerListBox*> box) {
			box->addButton(rpl::single(u"退出选中"_q), [=] {
				RunAction(controller, box, false);
			});
			box->addButton(rpl::single(u"解散选中"_q), [=] {
				RunAction(controller, box, true);
			});
		}) {
	}

};

} // namespace

void ShowDialogCleanupBox(
		not_null<Window::SessionController*> controller,
		Group group,
		std::vector<PeerId> selected) {
	if (group == Group::Normal && selected.size() == 1) {
		if (const auto peer = controller->session().data().peerLoaded(
				selected.front())) {
			group = GroupOf(peer);
		}
	}
	controller->show(Box<DialogCleanupBox>(
		controller,
		group,
		std::move(selected)));
}

} // namespace AyuFeatures::DialogCleanup
