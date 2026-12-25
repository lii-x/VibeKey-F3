#include "MacAppPolicy.h"

#import <Cocoa/Cocoa.h>

void macSetDockIconVisible(bool visible)
{
    NSApplication *app = [NSApplication sharedApplication];
    const NSApplicationActivationPolicy policy = visible
        ? NSApplicationActivationPolicyRegular
        : NSApplicationActivationPolicyAccessory;
    if (app.activationPolicy != policy)
        [app setActivationPolicy:policy];

    if (visible)
        [app activateIgnoringOtherApps:YES];
}
