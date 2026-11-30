#include "platform/mac/finder_bridge.h"
#import <AppKit/AppKit.h>

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 3) return 2;
        return pbfiler::platform::run_finder_bridge_agent(argv[1], argv[2]);
    }
}
