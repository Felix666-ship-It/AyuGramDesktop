// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#pragma once

#include "base/basic_types.h"
#include "data/data_peer_id.h"

#include <vector>

namespace Main {
class Session;
} // namespace Main

namespace Window {
class SessionController;
} // namespace Window

namespace AyuFeatures::DialogCleanup {

enum class Group {
	Normal,
	Created,
	Inaccessible,
};

void ShowDialogCleanupBox(
	not_null<Window::SessionController*> controller,
	Group group = Group::Normal,
	std::vector<PeerId> selected = {});

} // namespace AyuFeatures::DialogCleanup
