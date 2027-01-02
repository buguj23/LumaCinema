#pragma once

#include "core/HomeLibraryFilterModel.hpp"

#include <QtQml/qqmlregistration.h>

namespace luma {

struct HomeLibraryFilterModelForeign {
    Q_GADGET
    QML_FOREIGN(luma::HomeLibraryFilterModel)
    QML_NAMED_ELEMENT(HomeLibraryFilterModel)
};

} // namespace luma
