#import "AppDelegate.h"
#import "MainViewController.h"
#import <AVFoundation/AVFoundation.h>

@interface AppDelegate ()
@property (nonatomic, strong) MainViewController *main;
@end

@implementation AppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
	[[AVAudioSession sharedInstance] setCategory:AVAudioSessionCategoryPlayback error:nil];
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	self.main = [[MainViewController alloc] init];
	self.window.rootViewController = self.main;
	[self.window makeKeyAndVisible];
	return YES;
}

// Tapping a magnet link in Safari opens the app here.
- (BOOL)application:(UIApplication *)app openURL:(NSURL *)url options:(NSDictionary<NSString *, id> *)options {
	if ([url.scheme caseInsensitiveCompare:@"magnet"] != NSOrderedSame) return NO;
	[self.main openMagnet:url.absoluteString];
	return YES;
}

- (void)applicationDidEnterBackground:(UIApplication *)application {
	[self.main appDidLeave];
}

- (void)applicationWillEnterForeground:(UIApplication *)application {
	[self.main appWillReturn];
}

@end
