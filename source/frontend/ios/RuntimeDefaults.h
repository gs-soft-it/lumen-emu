#ifndef LUMEN_FRONTEND_IOS_RUNTIME_DEFAULTS_H_
#define LUMEN_FRONTEND_IOS_RUNTIME_DEFAULTS_H_

#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>

// Both FEX frameworks run inside the app and use the same preference domain.
enum
{
	LumenIOSStandardRuntimeWidth  = 1920,
	LumenIOSStandardRuntimeHeight = 1080,
};

typedef struct LumenIOSRenderSize
{
	uint32_t width;
	uint32_t height;
} LumenIOSRenderSize;

#define LumenIOSRenderHeightKey CFSTR("lumen.display.renderHeight")

static inline LumenIOSRenderSize LumenIOSCurrentRenderSize(void)
{
	const LumenIOSRenderSize hd = {1280, 720};
	const LumenIOSRenderSize fullHD = {LumenIOSStandardRuntimeWidth, LumenIOSStandardRuntimeHeight};
	const CFIndex height = CFPreferencesGetAppIntegerValue(LumenIOSRenderHeightKey, kCFPreferencesCurrentApplication, NULL);
	return height == hd.height ? hd : fullHD;
}

#ifdef __OBJC__
#import <Foundation/Foundation.h>

// Shared by dashboard controls and the runtime overlay. Read the current
// preferences when each session starts, matching Android display defaults.
static NSString* const LumenIOSShowFPSPreferenceKey = @"lumen.display.showFps";
static NSString* const LumenIOSControllerOpacityPreferenceKey = @"lumen.display.controllerOpacity";

static NSString* const LumenIOSGameAudioPreferenceKey = @"lumen.audio.enabled";

static inline BOOL LumenIOSGameAudioEnabled(void)
{
	NSUserDefaults* preferences = NSUserDefaults.standardUserDefaults;
	return [preferences objectForKey:LumenIOSGameAudioPreferenceKey] == nil ||
	       [preferences boolForKey:LumenIOSGameAudioPreferenceKey];
}

static inline BOOL LumenIOSShowFPS(void)
{
	NSUserDefaults* preferences = NSUserDefaults.standardUserDefaults;
	return [preferences objectForKey:LumenIOSShowFPSPreferenceKey] == nil ||
	       [preferences boolForKey:LumenIOSShowFPSPreferenceKey];
}

static inline NSInteger LumenIOSControllerOpacityPercent(void)
{
	NSUserDefaults* preferences = NSUserDefaults.standardUserDefaults;
	if ([preferences objectForKey:LumenIOSControllerOpacityPreferenceKey] == nil)
	{
		return 50;
	}
	return MAX(0, MIN(100, [preferences integerForKey:LumenIOSControllerOpacityPreferenceKey]));
}
#endif

#endif // LUMEN_FRONTEND_IOS_RUNTIME_DEFAULTS_H_
