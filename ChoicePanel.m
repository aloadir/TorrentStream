#import "ChoicePanel.h"

@implementation ChoicePanel

- (instancetype)init { return [super initWithStyle:UITableViewStyleGrouped]; }

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s { return (NSInteger)self.titles.count; }
- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s { return self.header; }
- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s { return self.footer; }

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p {
	UITableViewCell *cell = [t dequeueReusableCellWithIdentifier:@"c"]
		?: [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:@"c"];
	cell.textLabel.text = self.titles[(NSUInteger)p.row];
	cell.accessoryType = p.row == self.selected ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
	return cell;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p {
	[t deselectRowAtIndexPath:p animated:YES];
	if (p.row == self.selected) return;
	self.selected = p.row;
	[t reloadData];
	if (self.picked) self.picked(p.row);
}

@end
