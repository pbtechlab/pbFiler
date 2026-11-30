#pragma once
#include "platform/mac/finder_bridge.h"
#import <Foundation/Foundation.h>

namespace pbfiler::platform::finder_bridge {
NSString *port_name();
bool send_message(NSDictionary *message, double timeout, NSString *endpoint = nil);
void write_status(const std::filesystem::path &data, FinderBridgeState state,
                  std::string error = {});
std::filesystem::path document_path(NSString *document);
}
