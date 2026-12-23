#import <UIKit/UIKit.h>

@class SubtitlePanel;

@protocol SubtitlePanelDelegate <NSObject>
- (void)subtitlePanelDidChange:(SubtitlePanel *)panel;
@end

// The small window with the subtitle list, size, position and delay. It never pauses the video.
@interface SubtitlePanel : UITableViewController
@property (nonatomic, weak) id<SubtitlePanelDelegate> delegate;
@property (nonatomic, copy) NSArray<NSString *> *tracks; // titles, without "Off"
@property (nonatomic) NSInteger selected;                // -1 = off
@property (nonatomic) NSInteger size;                    // percent
@property (nonatomic) NSInteger position;                // percent of the screen height, 0 = bottom
@property (nonatomic) NSInteger delay;                   // tenths of a second, + = later
@end
