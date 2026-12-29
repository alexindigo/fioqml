// SPDX-License-Identifier: LGPL-3.0-or-later
#include "files.h"

namespace Fio {

Location Files::location(const QVariant &value) const { return Location::fromVariant(value); }

} // namespace Fio
