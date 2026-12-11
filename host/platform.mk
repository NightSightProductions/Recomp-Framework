# The platform a game is built for, and the compiler flags that select it. A target's makefile includes this file
# after it has set ARCH and MACOS_MIN, and puts $(TARGET_FLAGS) in its compile and link commands.
#
#   PLATFORM = macos           the default: what every game ships on
#   PLATFORM = ios             experimental (docs/ios.md): an iPhone or iPad
#   PLATFORM = ios-simulator   experimental: Xcode's iOS Simulator on this Mac
PLATFORM ?= macos
IOS_MIN  ?= 18.0

ifeq ($(PLATFORM),macos)
TARGET_FLAGS = $(ARCH) -mmacosx-version-min=$(MACOS_MIN)
else ifeq ($(PLATFORM),ios)
IOS_SDK := $(shell xcrun --sdk iphoneos --show-sdk-path)
TARGET_FLAGS = -target arm64-apple-ios$(IOS_MIN) -isysroot $(IOS_SDK) -DHOST_IOS
else ifeq ($(PLATFORM),ios-simulator)
IOS_SDK := $(shell xcrun --sdk iphonesimulator --show-sdk-path)
TARGET_FLAGS = -target arm64-apple-ios$(IOS_MIN)-simulator -isysroot $(IOS_SDK) -DHOST_IOS
else
$(error PLATFORM is "$(PLATFORM)": it can be macos, ios or ios-simulator)
endif

# 1 on either iOS platform, empty on macOS
PLATFORM_IS_IOS = $(if $(filter ios ios-simulator,$(PLATFORM)),1)
