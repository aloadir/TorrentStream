#import <UIKit/UIKit.h>

@interface FileRow : NSObject
@property (nonatomic) int index;
@property (nonatomic, copy) NSString *name, *detail;
@property (nonatomic) BOOL playable;
@end

// The list of videos inside a torrent.
@interface FilePicker : UITableViewController
@property (nonatomic, copy) NSArray<FileRow *> *rows;
@property (nonatomic) int current; // the video that is open, or -1
@property (nonatomic, copy) void (^picked)(int index);
@end
