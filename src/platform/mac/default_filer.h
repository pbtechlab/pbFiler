#pragma once

#include "platform/platform_actions.h"
#import <AppKit/AppKit.h>

namespace pbfiler::platform::default_filer {
// Inject workspace/defaults for tests without changing the user's associations.
bool is_default(NSBundle *bundle, NSWorkspace *workspace,
                NSUserDefaults *defaults = nil, NSString *viewer_domain = NSGlobalDomain);
void set_default(bool enable, NSBundle *bundle, NSWorkspace *workspace,
                 NSUserDefaults *defaults, DefaultFilerCallback completion,
                 NSString *viewer_domain = NSGlobalDomain);
}
