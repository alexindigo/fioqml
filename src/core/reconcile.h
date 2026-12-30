// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once
#include "place.h"

namespace Fio {

enum class Reconciled { Old, New, Both, Neither, Unknown };
bool namespaceObservationTrusted(std::optional<quint64> magic, int error);
bool canReconcileNames(const Place &oldPlace, const Place &newPlace, int error);
Reconciled reconcile(const Place &oldPlace, const Place &newPlace, const EntryFacts &item,
                     int error);
std::optional<EntryFacts> openedIdentity(int fd);

} // namespace Fio
