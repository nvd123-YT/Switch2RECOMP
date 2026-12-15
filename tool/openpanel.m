/* Native macOS file/folder picker for the tool (NSOpenPanel, modal).
   zenity/kdialog don't exist on macOS and an osascript chooser can open behind
   the app, which reads as "the button does nothing"; a real panel in-process
   is frontmost and modal like on Windows. Returns 1 picked, 0 cancelled. */
#import <AppKit/AppKit.h>
#include <stddef.h>
#include <string.h>

int px_open_panel_in(char *out, size_t n, const char *title, int folder, const char *dir)
{
    NSOpenPanel *panel = [NSOpenPanel openPanel];
    if (dir && dir[0]) [panel setDirectoryURL: [NSURL fileURLWithPath: [NSString stringWithUTF8String:dir]]];
    [panel setTitle: title ? [NSString stringWithUTF8String:title] : @"Pick"];
    [panel setCanChooseFiles: !folder];
    [panel setCanChooseDirectories: folder ? YES : NO];
    [panel setAllowsMultipleSelection: NO];
    [panel setTreatsFilePackagesAsDirectories: folder ? YES : NO];
    if ([panel runModal] != NSModalResponseOK) return 0;
    NSURL *url = [[panel URLs] firstObject];
    if (!url) return 0;
    const char *p = [[url path] UTF8String];
    if (!p) return 0;
    snprintf(out, n, "%s", p);
    return out[0] != 0;
}

int px_open_panel(char *out, size_t n, const char *title, int folder)
{
    return px_open_panel_in(out, n, title, folder, NULL);
}
