#!/bin/zsh
# Runs inside the macOS runtime. Lists the Mac apps LSM can open and renders each one's icon
# (as Finder shows it, 256x256 PNG) when it is missing or older than the app.
#
#   lsm-apps.sh [icon-dir]
#
# Output (stdout), one line per app:
#   APP <bundle id>\t<name>\t<version>\t<app path>\t<system: 0|1>\t<icon: 0 unchanged, 1 rendered>\t<category>
# <category> is LSApplicationCategoryType without "public.app-category." (developer-tools, …), or empty.
setopt NULL_GLOB
icons="${1:-$HOME/Library/Caches/LSM/icons}"
mkdir -p "$icons"
apps=(/Applications/*.app /Applications/*/*.app ~/Applications/*.app ~/Applications/*/*.app
      /System/Applications/*.app /System/Applications/Utilities/*.app)
# One JavaScript process for every app: starting osascript once per app takes ~0.3 s each.
osascript -l JavaScript - "$icons" $apps <<'JXA'
ObjC.import('AppKit');
function str(v) { return (v && !v.isNil()) ? ObjC.unwrap(v) : ''; }
function clean(s) { return String(s).replace(/[\t\r\n]/g, ' '); }
function run(argv) {
  var icons = argv[0], fm = $.NSFileManager.defaultManager, out = [], seen = {};
  for (var i = 1; i < argv.length; i++) {
    try {
      var path = argv[i];
      var b = $.NSBundle.bundleWithPath(path);
      if (!b || b.isNil()) continue;
      var id = str(b.bundleIdentifier);
      // The id becomes a host file name: keep to what bundle ids use.
      if (!id || !/^[A-Za-z0-9][A-Za-z0-9._-]*$/.test(id) || seen[id]) continue;
      seen[id] = true;
      var info = b.infoDictionary;
      if (!info || info.isNil()) continue;
      var name = str(info.objectForKey('CFBundleDisplayName')) || str(info.objectForKey('CFBundleName')) ||
                 path.split('/').pop().replace(/\.app$/, '');
      // Localized names (System Settings, not "System Preferences") where the bundle has them.
      var shown = str(fm.displayNameAtPath(path)).replace(/\.app$/, '');
      if (shown) name = shown;
      var ver = str(info.objectForKey('CFBundleShortVersionString'));
      var cat = str(info.objectForKey('LSApplicationCategoryType')).replace(/^public\.app-category\./, '');
      var png = icons + '/' + id + '.png', rendered = 0;
      var appDate = fm.attributesOfItemAtPathError(path + '/Contents/Info.plist', null);
      var pngDate = fm.attributesOfItemAtPathError(png, null);
      var appMtime = (!appDate || appDate.isNil()) ? null : appDate.fileModificationDate;
      var pngMtime = (!pngDate || pngDate.isNil()) ? null : pngDate.fileModificationDate;
      var stale = !pngMtime || pngMtime.isNil() || (appMtime && !appMtime.isNil() &&
        appMtime.compare(pngMtime) === $.NSOrderedDescending);
      if (stale) {
        // /Applications/Safari.app is a link into a cryptex: draw the app, not the link (no alias arrow).
        var real = str($.NSURL.fileURLWithPath(path).URLByResolvingSymlinksInPath.path) || path;
        var img = $.NSWorkspace.sharedWorkspace.iconForFile(real);
        if (img && !img.isNil()) {
          img.setSize($.NSMakeSize(256, 256));
          var rep = $.NSBitmapImageRep.alloc.initWithBitmapDataPlanesPixelsWidePixelsHighBitsPerSampleSamplesPerPixelHasAlphaIsPlanarColorSpaceNameBytesPerRowBitsPerPixel(
            null, 256, 256, 8, 4, true, false, 'NSCalibratedRGBColorSpace', 0, 0);
          $.NSGraphicsContext.saveGraphicsState;
          $.NSGraphicsContext.setCurrentContext($.NSGraphicsContext.graphicsContextWithBitmapImageRep(rep));
          img.drawInRectFromRectOperationFraction($.NSMakeRect(0, 0, 256, 256), $.NSZeroRect, 2, 1.0);
          $.NSGraphicsContext.restoreGraphicsState;
          if (rep.representationUsingTypeProperties(4, $()).writeToFileAtomically(png, true)) rendered = 1;
        }
      }
      var system = path.indexOf('/System/') === 0 ? 1 : 0;
      out.push('APP ' + [id, clean(name), clean(ver), clean(path), system, rendered, clean(cat)].join('\t'));
    } catch (e) {
      // Skip a single malformed or unreadable bundle instead of aborting the whole catalog.
    }
  }
  return out.join('\n');
}
JXA
