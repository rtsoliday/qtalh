// See ../../LICENSE.
#include "cocoa_accessibility.h"
#include <QAccessible>
#include <QString>
#include <cstring>
#include <dlfcn.h>
#import <AppKit/AppKit.h>
#import <objc/runtime.h>

#if QT_VERSION >= QT_VERSION_CHECK(6, 11, 0) && QT_VERSION < QT_VERSION_CHECK(6, 12, 0)
@interface NSObject (QtALHAccessibility)
- (BOOL)isManagedByParent;
@end

namespace {
ptrdiff_t identifierOffset;
using Dealloc = void (*)(id, SEL);
Dealloc originalDealloc;
void* (*cacheInstance)();
void (*removeNativeElement)(void*, QAccessible::Id);
QAccessible::Id identifier(id element) {
  QAccessible::Id result;
  std::memcpy(&result, reinterpret_cast<const char*>(element) + identifierOffset, sizeof(result));
  return result;
}
void deallocateElement(id element, SEL selector) {
  // Native representations do not own Qt interfaces: synthetic elements borrow
  // the table's ID, and real cells belong to QAccessibleTable's child cache.
  // Deleting either here leaves that cache with dangling pointers/IDs.
  const QAccessible::Id none = 0;
  std::memcpy(reinterpret_cast<char*>(element) + identifierOffset, &none, sizeof(none));
  originalDealloc(element, selector);
}
void removeElements(id, SEL, NSArray* elements) {
  // Retire only the native representation. Qt's model-change handling owns the
  // lifetime of cell interfaces; deleting them here corrupts its child cache.
  for (id element in elements)
    if (![element isManagedByParent])
      if (auto owned = identifier(element)) removeNativeElement(cacheInstance(), owned);
}
}
#endif

void alh::installCocoaAccessibilityWorkaround() {
#if QT_VERSION >= QT_VERSION_CHECK(6, 11, 0) && QT_VERSION < QT_VERSION_CHECK(6, 12, 0)
  static bool installed = false;
  if (installed || !QString::fromLatin1(qVersion()).startsWith("6.11.")) return;
  // QApplication has loaded the Cocoa plugin. Guard every private runtime
  // detail and limit the workaround to the Qt minor verified by the regression.
  Class element = NSClassFromString(@"QMacAccessibilityElement");
  if (!element) return; // offscreen/X11
  Ivar axid = class_getInstanceVariable(element, "axid");
  SEL dealloc = sel_registerName("dealloc");
  SEL remove = sel_registerName("removeElementsFromCache:");
  Method destroyMethod = class_getInstanceMethod(element, dealloc);
  Method removeMethod = class_getClassMethod(element, remove);
  if (!axid || std::strcmp(ivar_getTypeEncoding(axid), @encode(QAccessible::Id)) ||
      !destroyMethod || !removeMethod ||
      !class_getInstanceMethod(element, sel_registerName("isManagedByParent"))) return;
  // Resolve the two exported Qt-private cache operations without requiring
  // version-specific private SDK headers. Fail closed if the ABI differs.
  cacheInstance = reinterpret_cast<decltype(cacheInstance)>(
      dlsym(RTLD_DEFAULT, "_ZN16QAccessibleCache8instanceEv"));
  removeNativeElement = reinterpret_cast<decltype(removeNativeElement)>(
      dlsym(RTLD_DEFAULT, "_ZN16QAccessibleCache23removeAccessibleElementEj"));
  if (!cacheInstance || !removeNativeElement) return;
  identifierOffset = ivar_getOffset(axid);
  originalDealloc = reinterpret_cast<Dealloc>(method_getImplementation(destroyMethod));
  class_replaceMethod(element, dealloc, reinterpret_cast<IMP>(deallocateElement),
                      method_getTypeEncoding(destroyMethod));
  class_replaceMethod(object_getClass(element), remove, reinterpret_cast<IMP>(removeElements),
                      method_getTypeEncoding(removeMethod));
  installed = true;
#endif
}
