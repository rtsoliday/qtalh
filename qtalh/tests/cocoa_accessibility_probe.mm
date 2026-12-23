// Native selection queries for the Qt Cocoa regression. See ../../LICENSE.
#include <QAccessible>
#include <QWidget>
#import <AppKit/AppKit.h>
@interface NSObject (QtALHAccessibilityProbe)
+ (id)elementWithId:(QAccessible::Id)identifier;
- (NSArray*)accessibilitySelectedChildren;
- (NSArray*)accessibilityChildren;
- (NSString*)accessibilityLabel;
@end
int cocoaSelectedChildCount(QWidget* widget) {
  Class element = NSClassFromString(@"QMacAccessibilityElement");
  if (!element) return -1;
  auto iface = QAccessible::queryAccessibleInterface(widget);
  id native = [element elementWithId:QAccessible::uniqueId(iface)];
  // A hierarchy query materializes the placeholder cells, as Computer Use does.
  for (id row in [native accessibilityChildren])
    for (id cell in [row accessibilityChildren]) [cell accessibilityLabel];
  return int([[native accessibilitySelectedChildren] count]);
}
