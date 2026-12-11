#import <UIKit/UIKit.h>

#include <huxerui/app.h>

#import "PhotoStudioIOS-Swift.h"

extern "C" void hpk_photo_manage_extensions() { [PhotoStudioIOS showExtensions]; }

int main() {
  @autoreleasepool {
    [PhotoStudioIOS start];
    return huxerui::RunApplication();
  }
}
