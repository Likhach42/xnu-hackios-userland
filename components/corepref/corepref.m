#import <Foundation/Foundation.h>
#include <sys/stat.h>
#include <unistd.h>
int main(void) {
    NSArray *paths = @[@"/var/mobile/Library/Preferences/com.apple.coremedia.plist",
                       @"/var/root/Library/Preferences/com.apple.coremedia.plist"];
    for (NSString *p in paths) {
        NSMutableDictionary *d = [NSMutableDictionary dictionaryWithContentsOfFile:p];
        if (d == nil) d = [NSMutableDictionary dictionary];
        d[@"wirelessdisplay_max_count"] = @1;
        [[NSFileManager defaultManager] createDirectoryAtPath:[p stringByDeletingLastPathComponent] withIntermediateDirectories:YES attributes:nil error:nil];
        if (![d writeToFile:p atomically:YES]) {
            printf("corepref: %s write failed\n", p.UTF8String);
        } else {
            chmod(p.UTF8String, 0644);
            if ([p containsString:@"/mobile/"]) chown(p.UTF8String, 501, 501);
            printf("corepref: %s wirelessdisplay_max_count=1\n", p.UTF8String);
        }
    }
    return 0;
}
