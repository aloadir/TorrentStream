#import "MainViewController.h"
#import "ChoicePanel.h"
#import "FilePicker.h"
#import "SubtitlePanel.h"
#import <AVFoundation/AVFoundation.h>
#import <AVKit/AVKit.h>
#include "core/RecentLinks.hpp"
#include "core/StreamCore.hpp"
#include <memory>

static NSString *S(std::string const &s) {
	return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding]
		?: [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSISOLatin1StringEncoding] ?: @"";
}

static UIColor *RGB(int hex) {
	return [UIColor colorWithRed:((hex >> 16) & 255) / 255.0 green:((hex >> 8) & 255) / 255.0 blue:(hex & 255) / 255.0 alpha:1];
}

static NSUInteger const kMaxLogLines = 300;
static NSString *const kRecentKey = @"recentLinks";
static NSString *const kSizeKey = @"subtitleSize";         // percent
static NSString *const kPositionKey = @"subtitlePosition"; // percent of the screen height
static NSString *const kSoundKey = @"soundTrack";          // last choice
static NSString *const kLanguageKey = @"subtitleLanguage"; // last choice, "" = off

@interface MainViewController () <UITextFieldDelegate, UITableViewDataSource, UITableViewDelegate, SubtitlePanelDelegate, UIGestureRecognizerDelegate>
@property (nonatomic, strong) UITextField *field;
@property (nonatomic, strong) UIButton *startButton, *playButton, *videosButton, *stopButton;
@property (nonatomic, strong) UILabel *titleLabel, *stateLabel, *detailLabel;
@property (nonatomic, strong) UIProgressView *progress;
@property (nonatomic, strong) UITextView *logView;
@property (nonatomic, strong) UITableView *recentTable;
@property (nonatomic, strong) UILabel *recentEmpty;
@property (nonatomic, strong) UIButton *clearRecent;
@property (nonatomic, strong) NSMutableArray<NSString *> *logLines;
@property (nonatomic, strong) NSDateFormatter *logTime;
@property (nonatomic, strong) NSFileHandle *logFile;
@property (nonatomic, strong) NSTimer *timer;

@property (nonatomic, strong) AVPlayerViewController *playerVC;
@property (nonatomic, strong) AVPlayerItem *item;
@property (nonatomic) BOOL stalled;
@property (nonatomic) BOOL itemReady;      // iOS repeats "ready" for MKV; only the first one counts
@property (nonatomic) BOOL positionKnown;  // the item is where it should be, so its time can be trusted
@property (nonatomic) BOOL playWhenReady;
@property (nonatomic, strong) UIView *playerButtons;
@property (nonatomic, strong) UIButton *soundButton;
@property (nonatomic) NSInteger retries;
@property (nonatomic) CMTime lastTime;
@property (nonatomic, strong) UILabel *subtitleLabel;
@property (nonatomic, strong) UIButton *subtitleButton;
@property (nonatomic, strong) NSTimer *subtitleTimer;
@property (nonatomic, copy) NSString *subtitleText;
@property (nonatomic) NSInteger subtitleTrack;  // -1 = off
@property (nonatomic) NSInteger subtitleSize;   // percent
@property (nonatomic) NSInteger subtitlePosition; // percent, 0 = bottom
@property (nonatomic, strong) NSLayoutConstraint *subtitleHeight;
@property (nonatomic, copy) NSString *storageText;
@property (nonatomic) NSInteger storageAge;     // seconds since it was measured
@property (nonatomic) NSInteger subtitleDelay;  // tenths of a second
@property (nonatomic) BOOL subtitleChosen;      // a track was picked for this link

@property (nonatomic) BOOL autoPlayed;     // the player opened by itself once for this link
@property (nonatomic) BOOL askedForFile;
@end

@implementation MainViewController {
	std::unique_ptr<ts::StreamCore> _core;
	ts::RecentLinks _recent;
}

#pragma mark - Screen

- (UIStatusBarStyle)preferredStatusBarStyle { return UIStatusBarStyleLightContent; }

- (UIButton *)buttonWithTitle:(NSString *)title color:(UIColor *)color action:(SEL)action {
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	[b setTitle:title forState:UIControlStateNormal];
	[b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[b setTitleColor:[UIColor colorWithWhite:1 alpha:0.35] forState:UIControlStateDisabled];
	b.titleLabel.font = [UIFont boldSystemFontOfSize:19];
	b.backgroundColor = color;
	b.layer.cornerRadius = 8;
	[b.heightAnchor constraintEqualToConstant:50].active = YES;
	[b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
	return b;
}

- (UILabel *)labelWithSize:(CGFloat)size color:(UIColor *)color lines:(NSInteger)lines {
	UILabel *l = [[UILabel alloc] init];
	l.font = [UIFont systemFontOfSize:size];
	l.textColor = color;
	l.numberOfLines = lines;
	return l;
}

- (UIStackView *)row:(NSArray<UIView *> *)views equal:(BOOL)equal {
	UIStackView *s = [[UIStackView alloc] initWithArrangedSubviews:views];
	s.spacing = 12;
	s.distribution = equal ? UIStackViewDistributionFillEqually : UIStackViewDistributionFill;
	return s;
}

- (UIButton *)smallButton:(NSString *)title action:(SEL)action {
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	[b setTitle:title forState:UIControlStateNormal];
	b.titleLabel.font = [UIFont systemFontOfSize:16];
	[b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
	[b setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
	return b;
}

- (UIStackView *)columnWithHeader:(NSArray<UIView *> *)header content:(UIView *)content {
	UIStackView *top = [self row:header equal:NO];
	top.spacing = 18;
	[top.heightAnchor constraintEqualToConstant:36].active = YES;
	UIStackView *column = [[UIStackView alloc] initWithArrangedSubviews:@[top, content]];
	column.axis = UILayoutConstraintAxisVertical;
	column.spacing = 4;
	return column;
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.view.backgroundColor = RGB(0x14181F);
	self.logLines = [NSMutableArray array];
	self.logTime = [[NSDateFormatter alloc] init];
	self.logTime.dateFormat = @"HH:mm:ss";

	UILabel *name = [self labelWithSize:30 color:[UIColor whiteColor] lines:1];
	name.font = [UIFont boldSystemFontOfSize:30];
	name.text = @"TorrentStream";

	self.field = [[UITextField alloc] init];
	self.field.backgroundColor = RGB(0x232A35);
	self.field.textColor = [UIColor whiteColor];
	self.field.attributedPlaceholder = [[NSAttributedString alloc] initWithString:@"Magnet link"
		attributes:@{NSForegroundColorAttributeName: RGB(0x8A94A6)}];
	self.field.layer.cornerRadius = 8;
	self.field.leftView = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 14, 10)];
	self.field.leftViewMode = UITextFieldViewModeAlways;
	self.field.clearButtonMode = UITextFieldViewModeWhileEditing;
	self.field.autocorrectionType = UITextAutocorrectionTypeNo;
	self.field.autocapitalizationType = UITextAutocapitalizationTypeNone;
	self.field.keyboardAppearance = UIKeyboardAppearanceDark;
	self.field.keyboardType = UIKeyboardTypeURL;
	self.field.returnKeyType = UIReturnKeyGo;
	self.field.delegate = self;
	[self.field.heightAnchor constraintEqualToConstant:50].active = YES;

	UIButton *paste = [self buttonWithTitle:@"Paste" color:RGB(0x3A4557) action:@selector(pasteTapped)];
	[paste.widthAnchor constraintEqualToConstant:100].active = YES;

	self.startButton = [self buttonWithTitle:@"Start" color:RGB(0x2274C9) action:@selector(startTapped)];
	self.playButton = [self buttonWithTitle:@"Play" color:RGB(0x23885A) action:@selector(playTapped)];
	self.videosButton = [self buttonWithTitle:@"Videos" color:RGB(0x5B4B9A) action:@selector(chooseFile)];
	self.stopButton = [self buttonWithTitle:@"Stop & delete" color:RGB(0x8E3B3B) action:@selector(stopTapped)];

	self.titleLabel = [self labelWithSize:20 color:[UIColor whiteColor] lines:2];
	self.stateLabel = [self labelWithSize:18 color:RGB(0xFFC94D) lines:3];
	self.detailLabel = [self labelWithSize:16 color:RGB(0xB4BDCC) lines:3];
	self.progress = [[UIProgressView alloc] initWithProgressViewStyle:UIProgressViewStyleDefault];

	UILabel *logTitle = [self labelWithSize:15 color:RGB(0x8A94A6) lines:1];
	logTitle.text = @"Log";
	UIButton *clearLog = [self smallButton:@"Clear log" action:@selector(clearLogTapped)];
	UIButton *copyLog = [self smallButton:@"Copy log" action:@selector(copyLogTapped)];

	self.logView = [[UITextView alloc] init];
	self.logView.editable = NO;
	self.logView.backgroundColor = RGB(0x0D1015);
	self.logView.textColor = RGB(0x9FB0C6);
	self.logView.font = [UIFont fontWithName:@"Menlo" size:12];
	self.logView.layer.cornerRadius = 8;

	UILabel *recentTitle = [self labelWithSize:15 color:RGB(0x8A94A6) lines:1];
	recentTitle.text = @"Recent links";
	self.clearRecent = [self smallButton:@"Clear list" action:@selector(clearRecentTapped)];
	self.recentTable = [[UITableView alloc] initWithFrame:CGRectZero style:UITableViewStylePlain];
	self.recentTable.dataSource = self;
	self.recentTable.delegate = self;
	self.recentTable.rowHeight = 56;
	self.recentTable.backgroundColor = RGB(0x0D1015);
	self.recentTable.separatorColor = RGB(0x2B3340);
	self.recentTable.indicatorStyle = UIScrollViewIndicatorStyleWhite;
	self.recentTable.tableFooterView = [[UIView alloc] init]; // no lines below the last link
	self.recentTable.layer.cornerRadius = 8;
	self.recentEmpty = [self labelWithSize:15 color:RGB(0x8A94A6) lines:0];
	self.recentEmpty.text = @"The links you open appear here.";
	self.recentEmpty.textAlignment = NSTextAlignmentCenter;
	self.recentTable.backgroundView = self.recentEmpty;

	UIStackView *lists = [self row:@[
		[self columnWithHeader:@[recentTitle, self.clearRecent] content:self.recentTable],
		[self columnWithHeader:@[logTitle, clearLog, copyLog] content:self.logView],
	] equal:YES];
	lists.spacing = 20;

	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[
		name,
		[self row:@[self.field, paste] equal:NO],
		[self row:@[self.startButton, self.playButton, self.videosButton, self.stopButton] equal:YES],
		self.titleLabel, self.stateLabel, self.progress, self.detailLabel,
		lists,
	]];
	stack.axis = UILayoutConstraintAxisVertical;
	stack.spacing = 14;
	stack.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:stack];
	[NSLayoutConstraint activateConstraints:@[
		[stack.topAnchor constraintEqualToAnchor:self.topLayoutGuide.bottomAnchor constant:18],
		[stack.bottomAnchor constraintEqualToAnchor:self.bottomLayoutGuide.topAnchor constant:-18],
		[stack.leadingAnchor constraintEqualToAnchor:self.view.leadingAnchor constant:32],
		[stack.trailingAnchor constraintEqualToAnchor:self.view.trailingAnchor constant:-32],
	]];

	[self loadRecent];
	[self openCore];
	[self refresh];
	self.timer = [NSTimer scheduledTimerWithTimeInterval:1 target:self selector:@selector(refresh) userInfo:nil repeats:YES];
}

- (void)viewDidAppear:(BOOL)animated {
	[super viewDidAppear:animated];
	if (self.playerVC && !self.presentedViewController) [self closePlayer]; // "Done" was tapped
}

#pragma mark - Engine

- (void)openCore {
	NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
	NSString *base = [caches stringByAppendingPathComponent:@"com.torrentstream.ipad"];
	NSString *videos = [base stringByAppendingPathComponent:@"videos"];
	NSFileManager *fm = [NSFileManager defaultManager];
	[fm removeItemAtPath:videos error:nil]; // leftovers from the last run
	NSError *error = nil;
	if (![fm createDirectoryAtPath:videos withIntermediateDirectories:YES attributes:nil error:&error])
		[self addLog:[NSString stringWithFormat:@"cannot create %@: %@", videos, error.localizedDescription]];
	NSString *logPath = [base stringByAppendingPathComponent:@"log.txt"];
	[fm createFileAtPath:logPath contents:nil attributes:nil];
	self.logFile = [NSFileHandle fileHandleForWritingAtPath:logPath];

	[self addLog:[NSString stringWithFormat:@"TorrentStream %@, iOS %@, log file: %@",
		[NSBundle mainBundle].infoDictionary[@"CFBundleShortVersionString"], [UIDevice currentDevice].systemVersion, logPath]];

	__weak MainViewController *weakSelf = self;
	try {
		_core.reset(new ts::StreamCore(videos.fileSystemRepresentation, [weakSelf](std::string const &line) {
			NSString *text = S(line);
			dispatch_async(dispatch_get_main_queue(), ^{ [weakSelf addLog:text]; });
		}));
	} catch (std::exception const &e) {
		[self addLog:[NSString stringWithFormat:@"engine failed: %s", e.what()]];
	}
}

- (void)openMagnet:(NSString *)magnet {
	(void)self.view; // make sure the screen exists
	self.field.text = magnet;
	if (self.presentedViewController) [self dismissViewControllerAnimated:NO completion:nil];
	[self closePlayer];
	[self startTapped];
}

// The iPad 2 has 512 MB for everything: do not keep what the app does not need while it is away.
- (void)appDidLeave {
	if (!_core) return;
	UIApplication *app = [UIApplication sharedApplication];
	__block UIBackgroundTaskIdentifier task = [app beginBackgroundTaskWithExpirationHandler:^{
		[app endBackgroundTask:task];
		task = UIBackgroundTaskInvalid;
	}];
	_core->setBackground(true);
	__weak MainViewController *weakSelf = self;
	// The storage needs a moment to receive the last data; then free that memory too.
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.5 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		if (app.applicationState == UIApplicationStateBackground) [weakSelf freeMemory];
		if (task == UIBackgroundTaskInvalid) return;
		[app endBackgroundTask:task];
		task = UIBackgroundTaskInvalid;
	});
}

- (void)freeMemory {
	if (_core) _core->freeMemory();
}

- (void)appWillReturn {
	if (_core) _core->setBackground(false);
	if (_core) _core->restartServer();
}

#pragma mark - Buttons

- (BOOL)textFieldShouldReturn:(UITextField *)textField {
	[self startTapped];
	return YES;
}

- (void)pasteTapped {
	NSString *text = [UIPasteboard generalPasteboard].string ?: [UIPasteboard generalPasteboard].URL.absoluteString;
	self.field.text = text ?: @""; // replaces whatever was in the box
}

- (void)startTapped {
	[self.field resignFirstResponder];
	NSString *text = [self.field.text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	if (text.length == 0) { [self alert:@"Paste a magnet link first." title:@"No link"]; return; }
	if (!_core) { [self alert:@"The torrent engine did not start. See the log." title:@"Error"]; return; }
	std::string error;
	try { error = _core->start(text.UTF8String); }
	catch (std::exception const &e) { error = e.what(); }
	if (!error.empty()) { [self alert:S(error) title:@"Cannot open this link"]; return; }
	ts::Status opened = _core->status();
	_recent.add({opened.hash, opened.torrentName, text.UTF8String});
	[self saveRecent];
	self.askedForFile = NO;
	self.storageText = nil;
	[self forgetVideo];
	[UIApplication sharedApplication].idleTimerDisabled = YES; // sleep would stop the download
	[self refresh];
}

- (void)stopTapped {
	if (_core) _core->stop();
	[UIApplication sharedApplication].idleTimerDisabled = NO;
	[self addLog:@"stopped"];
	[self refresh];
}

- (void)playTapped { [self openPlayer]; }

- (void)copyLogTapped {
	NSString *version = [NSBundle mainBundle].infoDictionary[@"CFBundleShortVersionString"];
	[UIPasteboard generalPasteboard].string = [NSString stringWithFormat:@"TorrentStream %@, iOS %@\n%@", version,
		[UIDevice currentDevice].systemVersion, [self.logLines componentsJoinedByString:@"\n"]];
	[self alert:@"The log was copied." title:@"Copied"];
}

- (void)clearLogTapped {
	[self.logLines removeAllObjects];
	self.logView.text = @"";
	[self.logFile truncateFileAtOffset:0];
}

- (void)alert:(NSString *)message title:(NSString *)title {
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:message
		preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	if (!self.presentedViewController) [self presentViewController:a animated:YES completion:nil];
}

// Nothing from the previous video (position, subtitle, delay) applies to the next one.
- (void)forgetVideo {
	self.autoPlayed = NO;
	self.subtitleChosen = NO;
	self.subtitleTrack = -1;
	self.subtitleDelay = 0;
	self.retries = 0;
	self.lastTime = kCMTimeZero;
}

- (void)chooseFile {
	if (!_core || self.presentedViewController) return;
	NSMutableArray<FileRow *> *rows = [NSMutableArray array];
	for (ts::FileItem const &f : _core->videoFiles()) {
		FileRow *row = [[FileRow alloc] init];
		row.index = f.index;
		row.name = S(f.name);
		row.playable = f.playable;
		NSMutableString *detail = [NSMutableString stringWithFormat:@"%.0f MB", f.size / 1048576.0];
		if (!f.folder.empty()) [detail appendFormat:@" · %@", S(f.folder)];
		if (!f.playable) [detail appendString:@" · this app cannot play this format"];
		row.detail = detail;
		[rows addObject:row];
	}
	if (rows.count == 0) return;
	FilePicker *picker = [[FilePicker alloc] init];
	picker.rows = rows;
	picker.current = _core->status().file;
	__weak MainViewController *weakSelf = self;
	picker.picked = ^(int index) { [weakSelf pickFile:index]; };
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:picker];
	nav.modalPresentationStyle = UIModalPresentationFormSheet;
	[self presentViewController:nav animated:YES completion:nil];
}

- (void)pickFile:(int)index {
	if (!_core) return;
	ts::Status now = _core->status();
	if (now.file == index && now.state != ts::State::Error) { // the same video: just go back to it
		if (now.state == ts::State::Ready) [self openPlayer];
		return;
	}
	[self forgetVideo];
	_core->selectFile(index);
	[self refresh];
}

#pragma mark - Recent links

- (void)loadRecent {
	NSArray *saved = [[NSUserDefaults standardUserDefaults] arrayForKey:kRecentKey];
	for (NSDictionary *r in saved.reverseObjectEnumerator) { // saved newest first
		if (![r isKindOfClass:[NSDictionary class]]) continue;
		NSString *hash = r[@"hash"], *title = r[@"title"], *magnet = r[@"magnet"];
		if (![hash isKindOfClass:[NSString class]] || ![title isKindOfClass:[NSString class]]
			|| ![magnet isKindOfClass:[NSString class]]) continue;
		_recent.add({hash.UTF8String, title.UTF8String, magnet.UTF8String});
	}
	[self showRecent];
}

- (void)saveRecent {
	NSMutableArray *list = [NSMutableArray array];
	for (ts::RecentLink const &r : _recent.items())
		[list addObject:@{@"hash": S(r.hash), @"title": S(r.title), @"magnet": S(r.magnet)}];
	[[NSUserDefaults standardUserDefaults] setObject:list forKey:kRecentKey];
	[[NSUserDefaults standardUserDefaults] synchronize]; // keep it even if the app is closed by force
	[self showRecent];
}

- (void)clearRecentTapped {
	if (self.presentedViewController) return;
	UIAlertController *a = [UIAlertController alertControllerWithTitle:@"Clear the recent links?"
		message:@"This cannot be undone. The video that is open now is not affected." preferredStyle:UIAlertControllerStyleAlert];
	__weak MainViewController *weakSelf = self;
	[a addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel handler:nil]];
	[a addAction:[UIAlertAction actionWithTitle:@"Clear" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *x) {
		[weakSelf emptyRecent];
	}]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)emptyRecent {
	_recent = ts::RecentLinks();
	[self saveRecent];
}

- (void)showRecent {
	self.recentEmpty.hidden = !_recent.items().empty();
	self.clearRecent.enabled = !_recent.items().empty();
	[self.recentTable reloadData];
}

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return (NSInteger)_recent.items().size(); }

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p {
	UITableViewCell *cell = [t dequeueReusableCellWithIdentifier:@"recent"];
	if (!cell) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:@"recent"];
		cell.textLabel.font = [UIFont systemFontOfSize:15];
		cell.textLabel.textColor = [UIColor whiteColor];
		cell.textLabel.numberOfLines = 2;
		cell.selectedBackgroundView = [[UIView alloc] init];
		cell.selectedBackgroundView.backgroundColor = RGB(0x2274C9);
	}
	ts::RecentLink const &r = _recent.items()[(size_t)p.row];
	cell.textLabel.text = r.title.empty() ? [@"Unknown title " stringByAppendingString:S(r.hash.substr(0, 8))] : S(r.title);
	return cell;
}

- (void)tableView:(UITableView *)t willDisplayCell:(UITableViewCell *)cell forRowAtIndexPath:(NSIndexPath *)p {
	cell.backgroundColor = RGB(0x0D1015); // iOS 9 on iPad makes cells white unless this is set here
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p {
	[t deselectRowAtIndexPath:p animated:YES];
	if ((size_t)p.row >= _recent.items().size() || !_core) return;
	ts::RecentLink r = _recent.items()[(size_t)p.row];
	self.field.text = S(r.magnet);
	ts::Status now = _core->status();
	if (now.hash == r.hash && now.state != ts::State::Error) {
		// Already open: starting again would delete what was downloaded.
		if (now.state == ts::State::Ready) [self openPlayer];
		if (now.state == ts::State::ChooseFile) [self chooseFile];
		return;
	}
	[self startTapped];
}

- (NSString *)tableView:(UITableView *)t titleForDeleteConfirmationButtonForRowAtIndexPath:(NSIndexPath *)p { return @"Remove"; }

- (void)tableView:(UITableView *)t commitEditingStyle:(UITableViewCellEditingStyle)style forRowAtIndexPath:(NSIndexPath *)p {
	if (style != UITableViewCellEditingStyleDelete) return;
	_recent.remove((size_t)p.row);
	[self saveRecent];
}

#pragma mark - Status, once per second

- (void)refresh {
	ts::Status s;
	if (_core) s = _core->status();

	NSString *state = @"";
	switch (s.state) {
		case ts::State::Idle: state = @"Paste a magnet link and tap Start."; break;
		case ts::State::Metadata:
			state = s.peers > 0 ? @"Reading the torrent's details…" : @"Looking for people sharing this torrent…"; break;
		case ts::State::ChooseFile: state = @"This torrent has several videos. Tap Videos to choose one."; break;
		case ts::State::Buffering:
			state = s.buffer > 0 ? [NSString stringWithFormat:@"Buffering… %.0f%%", s.buffer * 100] : @"Reading the video's index…"; break;
		case ts::State::Ready: state = @"Ready to play."; break;
		case ts::State::Error: state = S(s.error); break;
	}
	if (_recent.setTitle(s.hash, s.torrentName)) [self saveRecent];
	self.titleLabel.text = S(s.title);
	self.stateLabel.text = state;
	self.progress.hidden = s.state == ts::State::Idle;
	self.progress.progress = s.fileProgress;
	self.detailLabel.text = s.state == ts::State::Idle ? @"" :
		[NSString stringWithFormat:@"Peers: %d (%d complete)   Down: %.0f KB/s   Up: %.0f KB/s   Downloaded: %.0f%%\n%@\n%@",
			s.peers, s.seeds, s.downRate / 1024.0, s.upRate / 1024.0, s.fileProgress * 100, S(s.videoInfo), [self storage]];
	self.playButton.enabled = s.state == ts::State::Ready;
	self.stopButton.enabled = s.state != ts::State::Idle;
	self.videosButton.enabled = s.videoCount > 1;
	self.videosButton.alpha = self.videosButton.enabled ? 1 : 0.5;
	self.playButton.alpha = self.playButton.enabled ? 1 : 0.5;
	self.stopButton.alpha = self.stopButton.enabled ? 1 : 0.5;

	BOOL busy = self.presentedViewController != nil
		|| [UIApplication sharedApplication].applicationState != UIApplicationStateActive;
	if (s.state == ts::State::ChooseFile && !self.askedForFile && !busy) {
		self.askedForFile = YES;
		[self chooseFile];
	}
	if (s.state == ts::State::Ready && !self.autoPlayed && !busy) {
		self.autoPlayed = YES;
		[self openPlayer];
	}
	if (self.item && self.positionKnown) {
		CMTime t = self.item.currentTime;
		CMTime left = CMTimeSubtract(self.item.duration, t);
		BOOL atEnd = CMTIME_IS_NUMERIC(left) && CMTimeGetSeconds(left) < 3;
		if (atEnd) self.lastTime = kCMTimeZero;
		else if (CMTIME_IS_NUMERIC(t)) self.lastTime = t; // to continue from here next time or after a failure
	}
}

- (NSString *)videosFolder {
	NSString *caches = NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES).firstObject;
	return [[caches stringByAppendingPathComponent:@"com.torrentstream.ipad"] stringByAppendingPathComponent:@"videos"];
}

// How much the downloaded videos take. Measured every 5 seconds.
- (NSString *)storage {
	if (self.storageText && ++self.storageAge < 5) return self.storageText;
	self.storageAge = 0;
	unsigned long long used = 0;
	NSURL *folder = [NSURL fileURLWithPath:[self videosFolder]];
	for (NSURL *file in [[NSFileManager defaultManager] enumeratorAtURL:folder
		includingPropertiesForKeys:@[NSURLTotalFileAllocatedSizeKey] options:0 errorHandler:nil]) {
		NSNumber *size = nil;
		[file getResourceValue:&size forKey:NSURLTotalFileAllocatedSizeKey error:nil];
		used += size.unsignedLongLongValue;
	}
	NSDictionary *disk = [[NSFileManager defaultManager] attributesOfFileSystemForPath:[self videosFolder] error:nil];
	self.storageText = [NSString stringWithFormat:@"Storage used: %.0f MB   Free on the iPad: %.1f GB", used / 1048576.0,
		[disk[NSFileSystemFreeSize] unsignedLongLongValue] / 1073741824.0];
	return self.storageText;
}

- (void)addLog:(NSString *)text {
	NSString *line = [NSString stringWithFormat:@"%@  %@", [self.logTime stringFromDate:[NSDate date]], text];
	NSLog(@"[TorrentStream] %@", text);
	[self.logLines addObject:line];
	if (self.logLines.count > kMaxLogLines) [self.logLines removeObjectAtIndex:0];
	[self.logFile writeData:[[line stringByAppendingString:@"\n"] dataUsingEncoding:NSUTF8StringEncoding]];
	self.logView.text = [self.logLines componentsJoinedByString:@"\n"];
	[self.logView scrollRangeToVisible:NSMakeRange(self.logView.text.length, 0)];
}

- (void)didReceiveMemoryWarning {
	[super didReceiveMemoryWarning];
	[self addLog:@"iOS says that memory is low"];
	[self freeMemory];
}

#pragma mark - Player

- (void)openPlayer {
	if (self.playerVC || self.presentedViewController) return;
	if (_core && !self.subtitleChosen) { // first time for this video: the same sound as last time, if it has it
		NSString *last = [[NSUserDefaults standardUserDefaults] stringForKey:kSoundKey];
		NSUInteger found = last.length ? [[self soundTitles] indexOfObject:last] : NSNotFound;
		if (found != NSNotFound) _core->selectAudio((int)found);
	}
	std::string url = _core ? _core->url() : "";
	if (url.empty()) return;
	self.retries = 0;
	self.playWhenReady = YES;
	[self addLog:@"opening the player"];
	self.playerVC = [[AVPlayerViewController alloc] init];
	[self loadItem:[NSURL URLWithString:S(url)]];
	__weak MainViewController *weakSelf = self;
	[self presentViewController:self.playerVC animated:YES completion:^{
		[weakSelf addSubtitleViews];
	}];
}

#pragma mark - Subtitles

- (NSString *)titleWithLanguage:(NSString *)language name:(NSString *)name {
	if (language.length == 0) return name;
	NSString *title = [[NSLocale localeWithLocaleIdentifier:@"en"] displayNameForKey:NSLocaleIdentifier value:language] ?: language;
	if (name.length && [name caseInsensitiveCompare:title] != NSOrderedSame) return [NSString stringWithFormat:@"%@ (%@)", title, name];
	return title;
}

// The sound tracks of an MP4, which iOS itself can switch.
- (AVMediaSelectionGroup *)soundGroup {
	if (!self.itemReady || (_core && !_core->audioTracks().empty())) return nil;
	return [self.item.asset mediaSelectionGroupForMediaCharacteristic:AVMediaCharacteristicAudible];
}

- (NSArray<NSString *> *)soundTitles {
	NSMutableArray *titles = [NSMutableArray array];
	for (ts::AudioInfo const &a : _core->audioTracks()) { // MKV
		NSString *title = [self titleWithLanguage:S(a.language) name:S(a.name)];
		if (title.length == 0) title = [NSString stringWithFormat:@"Track %d", (int)titles.count + 1];
		[titles addObject:[NSString stringWithFormat:@"%@ · %@", title, S(a.codec)]];
	}
	if (titles.count) return titles;
	for (AVMediaSelectionOption *o in [self soundGroup].options) { // MP4
		NSString *language = o.extendedLanguageTag;
		if ([language isEqualToString:@"und"]) language = nil;
		NSString *title = language.length ? [self titleWithLanguage:language name:@""] : @"";
		title = title.length ? [NSString stringWithFormat:@"%d · %@", (int)titles.count + 1, title]
			: [NSString stringWithFormat:@"Track %d", (int)titles.count + 1];
		[titles addObject:title];
	}
	if (titles.count == 0) for (AVPlayerItemTrack *t in self.item.tracks)
		if ([t.assetTrack.mediaType isEqualToString:AVMediaTypeAudio] && titles.count == 0) [titles addObject:@"Track 1"];
	return titles;
}

- (NSInteger)currentSound {
	if (!_core->audioTracks().empty()) return _core->audioTrack();
	AVMediaSelectionGroup *g = [self soundGroup];
	AVMediaSelectionOption *o = g ? [self.item selectedMediaOptionInMediaSelectionGroup:g] : nil;
	NSUInteger i = o ? [g.options indexOfObject:o] : NSNotFound;
	return i == NSNotFound ? 0 : (NSInteger)i;
}

// Same sound as last time, if this MP4 has it. (An MKV is handled before the player opens.)
- (void)useSavedSoundOfItem {
	AVMediaSelectionGroup *g = [self soundGroup];
	if (g.options.count < 2) return;
	NSString *last = [[NSUserDefaults standardUserDefaults] stringForKey:kSoundKey];
	NSUInteger i = last.length ? [[self soundTitles] indexOfObject:last] : NSNotFound;
	if (i < g.options.count) [self.item selectMediaOption:g.options[i] inMediaSelectionGroup:g];
}

- (void)soundButtonTapped {
	if (!self.playerVC || self.playerVC.presentedViewController || !_core) return;
	NSArray<NSString *> *titles = [self soundTitles];
	ChoicePanel *panel = [[ChoicePanel alloc] init];
	panel.header = @"Sound track";
	panel.titles = titles;
	panel.selected = [self currentSound];
	panel.footer = titles.count == 0 ? (self.itemReady ? @"This video has no sound that the app can play." : @"The video is still opening.")
		: titles.count == 1 ? @"This video has only one sound track." : nil;
	__weak MainViewController *weakSelf = self;
	panel.picked = ^(NSInteger index) { [weakSelf useSound:index title:titles[(NSUInteger)index]]; };
	[self showPanel:panel from:self.soundButton height:130 + 44 * (CGFloat)titles.count];
}

- (void)useSound:(NSInteger)index title:(NSString *)title {
	if (!self.item || !_core) return;
	[[NSUserDefaults standardUserDefaults] setObject:title forKey:kSoundKey];
	[self addLog:[@"sound: " stringByAppendingString:title]];
	if (_core->audioTracks().empty()) {
		AVMediaSelectionGroup *g = [self soundGroup];
		if (index < (NSInteger)g.options.count) [self.item selectMediaOption:g.options[(NSUInteger)index] inMediaSelectionGroup:g];
		return;
	}
	if (index == _core->audioTrack()) return;
	_core->selectAudio((int)index);
	CMTime now = self.item.currentTime;
	if (self.positionKnown && CMTIME_IS_NUMERIC(now)) self.lastTime = now;
	self.playWhenReady = self.playerVC.player.rate != 0 || self.stalled || !self.itemReady; // stay paused if it was
	[self loadItem:[NSURL URLWithString:S(_core->url())]]; // continues from the same moment
}

- (void)showPanel:(UIViewController *)panel from:(UIView *)button height:(CGFloat)height {
	panel.modalPresentationStyle = UIModalPresentationPopover;
	panel.preferredContentSize = CGSizeMake(360, MIN(600, height));
	panel.popoverPresentationController.sourceView = button;
	panel.popoverPresentationController.sourceRect = button.bounds;
	panel.popoverPresentationController.permittedArrowDirections = UIPopoverArrowDirectionUp | UIPopoverArrowDirectionRight;
	[self.playerVC presentViewController:panel animated:YES completion:nil];
}

- (UIButton *)playerButton:(NSString *)title action:(SEL)action {
	UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
	[b setTitle:title forState:UIControlStateNormal];
	[b setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	b.titleLabel.font = [UIFont boldSystemFontOfSize:17];
	b.backgroundColor = [UIColor colorWithWhite:0 alpha:0.65];
	b.layer.cornerRadius = 8;
	b.layer.borderWidth = 1;
	b.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.35].CGColor;
	b.translatesAutoresizingMaskIntoConstraints = NO;
	[b addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
	return b;
}

- (NSArray<NSString *> *)subtitleTitles {
	NSMutableArray *titles = [NSMutableArray array];
	for (ts::SubtitleInfo const &i : _core->subtitles()) {
		NSString *title = [self titleWithLanguage:S(i.language) name:S(i.name)];
		if (title.length == 0) title = [NSString stringWithFormat:@"Subtitle %d", i.id + 1];
		[titles addObject:title];
	}
	return titles;
}

- (void)addSubtitleViews {
	if (!self.playerVC || !_core) return;
	NSInteger saved = [[NSUserDefaults standardUserDefaults] integerForKey:kSizeKey];
	self.subtitleSize = saved ? saved : 100;
	NSNumber *position = [[NSUserDefaults standardUserDefaults] objectForKey:kPositionKey];
	self.subtitlePosition = [position isKindOfClass:[NSNumber class]] ? MAX(0, MIN(90, position.integerValue)) : 8;

	// Use the same choice as last time, if this video has it.
	if (!self.subtitleChosen) {
		self.subtitleChosen = YES;
		NSString *last = [[NSUserDefaults standardUserDefaults] stringForKey:kLanguageKey];
		NSUInteger found = last.length ? [[self subtitleTitles] indexOfObject:last] : NSNotFound;
		self.subtitleTrack = found == NSNotFound ? -1 : (NSInteger)found;
	}
	_core->selectSubtitle((int)self.subtitleTrack);

	// The text goes between the video and the player's own controls.
	UIView *overlay = self.playerVC.contentOverlayView;
	UILabel *label = [[UILabel alloc] init];
	label.numberOfLines = 0;
	label.textAlignment = NSTextAlignmentCenter;
	label.translatesAutoresizingMaskIntoConstraints = NO;
	label.layer.shadowColor = [UIColor blackColor].CGColor;
	label.layer.shadowOpacity = 1;
	label.layer.shadowRadius = 2;
	label.layer.shadowOffset = CGSizeMake(0, 1);
	label.layer.shouldRasterize = YES;
	label.layer.rasterizationScale = [UIScreen mainScreen].scale;
	[overlay addSubview:label];
	[NSLayoutConstraint activateConstraints:@[
		[label.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
		[label.widthAnchor constraintLessThanOrEqualToAnchor:overlay.widthAnchor multiplier:0.9],
		[label.topAnchor constraintGreaterThanOrEqualToAnchor:overlay.topAnchor], // never leaves the screen
	]];
	self.subtitleLabel = label;
	[self placeSubtitle];
	self.subtitleText = nil;

	UIView *view = self.playerVC.view;
	UIView *buttons = [[UIView alloc] init];
	buttons.translatesAutoresizingMaskIntoConstraints = NO;
	self.soundButton = [self playerButton:@"Sound" action:@selector(soundButtonTapped)];
	self.subtitleButton = [self playerButton:@"Subtitles" action:@selector(subtitleButtonTapped)];
	[buttons addSubview:self.soundButton];
	[buttons addSubview:self.subtitleButton];
	[view addSubview:buttons];
	[NSLayoutConstraint activateConstraints:@[
		[buttons.topAnchor constraintEqualToAnchor:view.topAnchor constant:84], // below the player's top bar
		[buttons.trailingAnchor constraintEqualToAnchor:view.trailingAnchor constant:-20],
		[buttons.heightAnchor constraintEqualToConstant:44],
		[self.soundButton.leadingAnchor constraintEqualToAnchor:buttons.leadingAnchor],
		[self.soundButton.topAnchor constraintEqualToAnchor:buttons.topAnchor],
		[self.soundButton.bottomAnchor constraintEqualToAnchor:buttons.bottomAnchor],
		[self.soundButton.widthAnchor constraintEqualToConstant:90],
		[self.subtitleButton.leadingAnchor constraintEqualToAnchor:self.soundButton.trailingAnchor constant:12],
		[self.subtitleButton.trailingAnchor constraintEqualToAnchor:buttons.trailingAnchor],
		[self.subtitleButton.topAnchor constraintEqualToAnchor:buttons.topAnchor],
		[self.subtitleButton.bottomAnchor constraintEqualToAnchor:buttons.bottomAnchor],
		[self.subtitleButton.widthAnchor constraintEqualToConstant:112],
	]];
	self.playerButtons = buttons;

	// A tap anywhere brings the button back, together with the player's controls.
	UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(showSubtitleButton)];
	tap.cancelsTouchesInView = NO;
	tap.delegate = self;
	[view addGestureRecognizer:tap];
	[self showSubtitleButton];

	[self.subtitleTimer invalidate];
	self.subtitleTimer = [NSTimer timerWithTimeInterval:0.1 target:self selector:@selector(updateSubtitle) userInfo:nil repeats:YES];
	[[NSRunLoop mainRunLoop] addTimer:self.subtitleTimer forMode:NSRunLoopCommonModes];
}

- (void)removeSubtitleViews {
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(hideSubtitleButton) object:nil];
	[self.subtitleTimer invalidate];
	self.subtitleTimer = nil;
	[self.subtitleLabel removeFromSuperview];
	[self.playerButtons removeFromSuperview];
	self.playerButtons = nil;
	self.soundButton = nil;
	self.subtitleLabel = nil;
	self.subtitleButton = nil;
}

- (BOOL)gestureRecognizer:(UIGestureRecognizer *)a shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)b {
	return YES;
}

- (void)showSubtitleButton {
	[self.playerButtons.superview bringSubviewToFront:self.playerButtons];
	[UIView animateWithDuration:0.2 animations:^{ self.playerButtons.alpha = 1; }];
	[NSObject cancelPreviousPerformRequestsWithTarget:self selector:@selector(hideSubtitleButton) object:nil];
	[self performSelector:@selector(hideSubtitleButton) withObject:nil afterDelay:5];
}

- (void)hideSubtitleButton {
	[UIView animateWithDuration:0.4 animations:^{ self.playerButtons.alpha = 0; }]; // alpha 0 = not tappable
}

- (void)subtitleButtonTapped {
	if (!self.playerVC || self.playerVC.presentedViewController || !_core) return;
	SubtitlePanel *panel = [[SubtitlePanel alloc] init];
	panel.delegate = self;
	panel.tracks = [self subtitleTitles];
	panel.selected = self.subtitleTrack;
	panel.size = self.subtitleSize;
	panel.position = self.subtitlePosition;
	panel.delay = self.subtitleDelay;
	[self showPanel:panel from:self.subtitleButton height:530 + 44 * (CGFloat)panel.tracks.count];
}

- (void)subtitlePanelDidChange:(SubtitlePanel *)panel {
	NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
	if (panel.selected != self.subtitleTrack) {
		self.subtitleTrack = panel.selected;
		NSString *title = panel.selected < 0 ? @"" : panel.tracks[panel.selected];
		[defaults setObject:title forKey:kLanguageKey];
		if (_core) _core->selectSubtitle((int)panel.selected);
		[self addLog:[NSString stringWithFormat:@"subtitles: %@", title.length ? title : @"off"]];
	}
	self.subtitleDelay = panel.delay;
	self.subtitleSize = panel.size;
	[defaults setInteger:panel.size forKey:kSizeKey];
	if (panel.position != self.subtitlePosition) {
		self.subtitlePosition = panel.position;
		[defaults setInteger:panel.position forKey:kPositionKey];
		[self placeSubtitle];
	}
	self.subtitleText = nil; // draw again
	[self updateSubtitle];
}

// The bottom of the text goes at this percentage of the height, with the iPad upright or on its side.
- (void)placeSubtitle {
	UIView *overlay = self.subtitleLabel.superview;
	if (!overlay) return;
	self.subtitleHeight.active = NO;
	self.subtitleHeight = [NSLayoutConstraint constraintWithItem:self.subtitleLabel attribute:NSLayoutAttributeBottom
		relatedBy:NSLayoutRelationEqual toItem:overlay attribute:NSLayoutAttributeBottom
		multiplier:1 - self.subtitlePosition / 100.0 constant:0];
	self.subtitleHeight.priority = 900;
	self.subtitleHeight.active = YES;
}

- (void)updateSubtitle {
	if (!self.subtitleLabel || !self.item || !_core) return;
	double now = CMTimeGetSeconds(self.item.currentTime);
	if (!isfinite(now)) return;
	NSString *text = S(_core->subtitleAt(now - self.subtitleDelay / 10.0));
	if (text.length == 0 && self.subtitleTrack >= 0 && _core->subtitleLoading()) text = @"…";
	if (self.subtitleText && [text isEqualToString:self.subtitleText]) return;
	self.subtitleText = text;
	self.subtitleLabel.attributedText = [[NSAttributedString alloc] initWithString:text attributes:@{
		NSFontAttributeName: [UIFont boldSystemFontOfSize:34 * self.subtitleSize / 100.0],
		NSForegroundColorAttributeName: [UIColor whiteColor],
		NSStrokeColorAttributeName: [UIColor blackColor],
		NSStrokeWidthAttributeName: @(-3), // negative = fill and outline
	}];
	self.subtitleLabel.textAlignment = NSTextAlignmentCenter;
}

#pragma mark - Player item

- (void)loadItem:(NSURL *)url {
	[self dropItem];
	self.stalled = NO;
	self.itemReady = NO;
	self.positionKnown = NO;
	self.item = [AVPlayerItem playerItemWithURL:url];
	[self.item addObserver:self forKeyPath:@"status" options:0 context:NULL];
	[self.item addObserver:self forKeyPath:@"playbackLikelyToKeepUp" options:0 context:NULL];
	NSNotificationCenter *c = [NSNotificationCenter defaultCenter];
	[c addObserver:self selector:@selector(playbackStalled:) name:AVPlayerItemPlaybackStalledNotification object:self.item];
	[c addObserver:self selector:@selector(playerNote:) name:AVPlayerItemNewErrorLogEntryNotification object:self.item];
	[c addObserver:self selector:@selector(playbackEnded:) name:AVPlayerItemDidPlayToEndTimeNotification object:self.item];
	[c addObserver:self selector:@selector(playbackBroke:) name:AVPlayerItemFailedToPlayToEndTimeNotification object:self.item];
	if (self.playerVC.player) [self.playerVC.player replaceCurrentItemWithPlayerItem:self.item];
	else self.playerVC.player = [AVPlayer playerWithPlayerItem:self.item];
}

- (void)dropItem {
	if (!self.item) return;
	[self.item removeObserver:self forKeyPath:@"status"];
	[self.item removeObserver:self forKeyPath:@"playbackLikelyToKeepUp"];
	NSNotificationCenter *c = [NSNotificationCenter defaultCenter];
	[c removeObserver:self name:AVPlayerItemPlaybackStalledNotification object:self.item];
	[c removeObserver:self name:AVPlayerItemNewErrorLogEntryNotification object:self.item];
	[c removeObserver:self name:AVPlayerItemDidPlayToEndTimeNotification object:self.item];
	[c removeObserver:self name:AVPlayerItemFailedToPlayToEndTimeNotification object:self.item];
	self.item = nil;
}

- (void)closePlayer {
	if (!self.playerVC) return;
	[self removeSubtitleViews];
	[self.playerVC.player pause];
	[self dropItem];
	[self.playerVC.player replaceCurrentItemWithPlayerItem:nil];
	self.playerVC.player = nil;
	self.playerVC = nil;
	[self addLog:@"player closed"];
	[self freeMemory];
}

- (void)observeValueForKeyPath:(NSString *)key ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
	NSString *what = [key copy];
	dispatch_async(dispatch_get_main_queue(), ^{
		if (object != self.item) return;
		if ([what isEqualToString:@"status"]) [self itemStatusChanged];
		else if (self.stalled && self.item.playbackLikelyToKeepUp) {
			// iOS 9 does not resume by itself after waiting for data.
			self.stalled = NO;
			[self addLog:@"enough data again, resuming"];
			[self.playerVC.player play];
		}
	});
}

- (void)itemStatusChanged {
	if (self.item.status == AVPlayerItemStatusReadyToPlay) {
		// For an MKV, iOS says "ready" again and again after a jump. Going back to the last position
		// and pressing play every time made the video loop and the pause button useless.
		if (self.itemReady) return;
		self.itemReady = YES;
		[self addLog:@"player ready"];
		[self useSavedSoundOfItem];
		if (CMTimeGetSeconds(self.lastTime) > 3) {
			__weak MainViewController *weakSelf = self;
			AVPlayerItem *item = self.item;
			[item seekToTime:self.lastTime completionHandler:^(BOOL finished) {
				dispatch_async(dispatch_get_main_queue(), ^{ if (weakSelf.item == item) weakSelf.positionKnown = YES; });
			}];
		} else {
			self.positionKnown = YES;
		}
		if (self.playWhenReady) [self.playerVC.player play];
	} else if (self.item.status == AVPlayerItemStatusFailed) {
		[self playerFailed:self.item.error];
	}
}

- (void)playbackStalled:(NSNotification *)n {
	dispatch_async(dispatch_get_main_queue(), ^{
		self.stalled = YES;
		[self addLog:@"playback is waiting for data"];
	});
}

// Small problems that the iOS player reports about the parts of an MKV.
- (void)playerNote:(NSNotification *)n {
	dispatch_async(dispatch_get_main_queue(), ^{
		AVPlayerItemErrorLogEvent *e = self.item.errorLog.events.lastObject;
		if (e) [self addLog:[NSString stringWithFormat:@"player note: %@ %ld %@", e.errorDomain, (long)e.errorStatusCode, e.errorComment ?: @""]];
	});
}

- (void)playbackEnded:(NSNotification *)n {
	dispatch_async(dispatch_get_main_queue(), ^{
		self.lastTime = kCMTimeZero;
		[self addLog:@"end of the video"];
	});
}

- (void)playbackBroke:(NSNotification *)n {
	NSError *error = n.userInfo[AVPlayerItemFailedToPlayToEndTimeErrorKey];
	dispatch_async(dispatch_get_main_queue(), ^{ [self playerFailed:error]; });
}

- (void)playerFailed:(NSError *)error {
	if (!self.playerVC) return;
	NSError *cause = error.userInfo[NSUnderlyingErrorKey];
	[self addLog:[NSString stringWithFormat:@"player error: %@ (%@ %ld) %@", error.localizedDescription, error.domain,
		(long)error.code, cause ? [NSString stringWithFormat:@"/ %@ %ld", cause.domain, (long)cause.code] : @""]];
	if (self.retries < 3 && _core) {
		self.retries++;
		[self addLog:@"trying again"];
		self.playWhenReady = YES;
		[self loadItem:[NSURL URLWithString:S(_core->url())]];
		return;
	}
	NSString *message = error.localizedDescription ?: @"Unknown error";
	__weak MainViewController *weakSelf = self;
	[self dismissViewControllerAnimated:YES completion:^{
		[weakSelf closePlayer];
		[weakSelf alert:message title:@"The iPad could not play this video"];
	}];
}

@end
