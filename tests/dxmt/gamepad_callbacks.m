// Exercise the same notification handlers as a macOS controller, without pairing hardware.
#include "gamepad.m"
#include <assert.h>

@interface TestController : NSObject
@property GCControllerPlayerIndex playerIndex;
@end

@implementation TestController
- (id)extendedGamepad {
    return self;
}
- (NSString *)vendorName {
    return @"Test controller";
}
@end

void test_gamepad_callbacks(void) {
    @autoreleasepool {
        GCController *controller = (GCController *)[TestController new];
        controller_connected(controller);
        assert(controller.playerIndex == 0);
        controller_disconnected(controller);
    }
}
