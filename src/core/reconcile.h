// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "place.h"

namespace Fio {

enum class Reconciled { Old, New, Both, Neither, Unknown };
Reconciled reconcile(const Place &oldPlace, const Place &newPlace, const EntryFacts &item);
std::optional<EntryFacts> openedIdentity(int fd);

} // namespace Fio
