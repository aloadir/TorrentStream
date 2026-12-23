#import "FilePicker.h"

@implementation FileRow
@end

// Name over details, with a height that follows the length of the name.
@interface FileCell : UITableViewCell
@property (nonatomic, strong) UILabel *nameLabel, *infoLabel;
@end

@implementation FileCell
- (instancetype)initWithStyle:(UITableViewCellStyle)style reuseIdentifier:(NSString *)identifier {
	if (!(self = [super initWithStyle:style reuseIdentifier:identifier])) return nil;
	_nameLabel = [[UILabel alloc] init];
	_nameLabel.font = [UIFont systemFontOfSize:17];
	_nameLabel.numberOfLines = 0; // the episode number is often near the end of a long name
	_infoLabel = [[UILabel alloc] init];
	_infoLabel.font = [UIFont systemFontOfSize:14];
	_infoLabel.numberOfLines = 0;
	UIView *v = self.contentView;
	for (UILabel *l in @[_nameLabel, _infoLabel]) {
		l.translatesAutoresizingMaskIntoConstraints = NO;
		[v addSubview:l];
		[l.leadingAnchor constraintEqualToAnchor:v.leadingAnchor constant:16].active = YES;
		[l.trailingAnchor constraintEqualToAnchor:v.trailingAnchor constant:-12].active = YES;
	}
	[_nameLabel.topAnchor constraintEqualToAnchor:v.topAnchor constant:11].active = YES;
	[_infoLabel.topAnchor constraintEqualToAnchor:_nameLabel.bottomAnchor constant:4].active = YES;
	[_infoLabel.bottomAnchor constraintEqualToAnchor:v.bottomAnchor constant:-11].active = YES;
	return self;
}
@end

@implementation FilePicker

- (instancetype)init {
	if ((self = [super initWithStyle:UITableViewStylePlain])) _current = -1;
	return self;
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"Choose a video";
	self.tableView.rowHeight = UITableViewAutomaticDimension;
	self.tableView.estimatedRowHeight = 72;
	self.tableView.tableFooterView = [[UIView alloc] init];
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc]
		initWithBarButtonSystemItem:UIBarButtonSystemItemCancel target:self action:@selector(cancelTapped)];
}

- (void)viewDidAppear:(BOOL)animated {
	[super viewDidAppear:animated];
	for (NSUInteger i = 0; i < self.rows.count; i++) {
		if (self.rows[i].index != self.current) continue;
		[self.tableView scrollToRowAtIndexPath:[NSIndexPath indexPathForRow:(NSInteger)i inSection:0]
			atScrollPosition:UITableViewScrollPositionNone animated:YES];
	}
}

- (void)cancelTapped { [self dismissViewControllerAnimated:YES completion:nil]; }

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return (NSInteger)self.rows.count; }

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p {
	FileCell *cell = [t dequeueReusableCellWithIdentifier:@"file"]
		?: [[FileCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:@"file"];
	FileRow *r = self.rows[(NSUInteger)p.row];
	cell.nameLabel.text = r.name;
	cell.infoLabel.text = r.detail;
	cell.nameLabel.textColor = r.playable ? [UIColor blackColor] : [UIColor lightGrayColor];
	cell.infoLabel.textColor = r.playable ? [UIColor darkGrayColor] : [UIColor lightGrayColor];
	cell.selectionStyle = r.playable ? UITableViewCellSelectionStyleDefault : UITableViewCellSelectionStyleNone;
	cell.accessoryType = r.index == self.current ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
	return cell;
}

- (NSIndexPath *)tableView:(UITableView *)t willSelectRowAtIndexPath:(NSIndexPath *)p {
	return self.rows[(NSUInteger)p.row].playable ? p : nil;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p {
	int index = self.rows[(NSUInteger)p.row].index;
	void (^picked)(int) = self.picked;
	[self dismissViewControllerAnimated:YES completion:^{ if (picked) picked(index); }];
}

@end
