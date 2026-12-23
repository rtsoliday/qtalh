// Local workaround for Qt's Cocoa selected-cell lifetime bug. See ../../LICENSE.
#pragma once
#include <QtGlobal>
namespace alh {
#ifdef Q_OS_MACOS
void installCocoaAccessibilityWorkaround();
#else
inline void installCocoaAccessibilityWorkaround() {}
#endif
}
