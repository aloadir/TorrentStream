#import <UIKit/UIKit.h>

// A small list with one choice marked. It never pauses the video.
@interface ChoicePanel : UITableViewController
@property (nonatomic, copy) NSString *header, *footer;
@property (nonatomic, copy) NSArray<NSString *> *titles;
@property (nonatomic) NSInteger selected;
@property (nonatomic, copy) void (^picked)(NSInteger index);
@end
