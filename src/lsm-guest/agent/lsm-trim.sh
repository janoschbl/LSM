#!/bin/zsh
# Runtime profile: gives the machine to the user's apps, not to macOS.
# Runs inside the runtime (as the runtime user, passwordless sudo). Idempotent and versioned:
# services are disabled persistently (launchd override database on the Data volume) and stopped
# now. Nothing on the sealed system volume is touched.
#
# Kept on purpose, because apps rely on them: accountsd, cloudd (CloudKit), contactsd, quicklook,
# talagent (window restoration), usernoted, coreaudiod, networking, mobileassetd (fonts),
# keychain/security, WindowServer/Dock/Finder (the session), wallpaper (LSM's backdrop).
VERSION=9
STAMP=/Library/LSM/trim-version
OLD_STAMP=/Library/WSM/trim-version
U=$(id -u)
# The stamp alone isn't proof: launchd writes its override database lazily, so a runtime that
# was powered off right after trimming kept the stamp but lost the disables (seen: 10 of ~140).
# Re-apply whenever a sentinel job is no longer disabled.
applied() { launchctl print-disabled gui/$U 2>/dev/null | grep -q '"com.apple.tipsd" => disabled' &&
            launchctl print-disabled gui/$U 2>/dev/null | grep -q '"com.apple.suggestd" => disabled'; }
[[ "$1" != "--force" && "$(cat $STAMP 2>/dev/null || cat $OLD_STAMP 2>/dev/null)" == "$VERSION" ]] && applied && { echo "trim: up to date (v$VERSION)"; exit 0; }

user_jobs=(
  # Siri, Apple Intelligence, suggestions, knowledge graph
  com.apple.assistantd com.apple.assistant_service com.apple.assistant_cdmd com.apple.siri.context.service
  com.apple.siriactionsd com.apple.siriinferenced com.apple.siriknowledged com.apple.sirittsd com.apple.SiriTTSTrainingAgent
  com.apple.intelligencecontextd com.apple.intelligenceflowd com.apple.intelligenceplatformd com.apple.intelligencetasksd
  com.apple.generativeexperiencesd com.apple.knowledge-agent com.apple.knowledgeconstructiond com.apple.suggestd
  com.apple.duetexpertd com.apple.parsecd com.apple.parsec-fbf com.apple.triald com.apple.mlhostd com.apple.translationd
  com.apple.spotlightknowledged com.apple.spotlightknowledged.importer com.apple.spotlightknowledged.updater
  com.apple.ContextStoreAgent com.apple.routined com.apple.CoreRoutine.helperservice com.apple.biomesyncd
  # Spotlight UI and indexing helpers
  com.apple.Spotlight com.apple.corespotlightd com.apple.managedcorespotlightd com.apple.metadata.mdbulkimport com.apple.helpd
  # Messages, FaceTime, calls, continuity, sharing
  com.apple.imagent com.apple.imcore.imtransferagent com.apple.imdpersistence.IMDPersistenceAgent
  com.apple.telephonyutilities.callservicesd com.apple.callhistoryd com.apple.CallHistoryPluginHelper com.apple.CallHistorySyncHelper
  com.apple.callintelligenced com.apple.sharingd com.apple.rapportd com.apple.RapportUIAgent com.apple.StatusKitAgent
  com.apple.sociallayerd com.apple.liveactivitiesd
  # Find My, family, Screen Time, device management
  com.apple.findmy.findmylocateagent com.apple.findmymacmessenger com.apple.icloud.findmydeviced.findmydevice-user-agent
  com.apple.icloud.searchpartyuseragent com.apple.familycircled com.apple.familynotificationd com.apple.FamilyControlsAgent
  com.apple.familycontrols.useragent com.apple.ScreenTimeAgent com.apple.ScreenTimeSettingsAgent com.apple.UsageTrackingAgent
  com.apple.dmd com.apple.AppSSOAgent
  # Photos, media, iCloud Drive, Music/TV libraries
  com.apple.photoanalysisd com.apple.photolibraryd com.apple.mediaanalysisd com.apple.cloudphotod com.apple.CloudPhotosConfiguration
  com.apple.amp.mediasharingd com.apple.AMPLibraryAgent com.apple.itunescloudd com.apple.bird
  # Ads, updates (the App Store and Apple ID stay on: see store_user below)
  com.apple.ap.adprivacyd com.apple.ap.promotedcontentd com.apple.SoftwareUpdateNotificationManager com.apple.financed
  # Widgets, news, weather, tips, games, home, wallet, maps, location history
  com.apple.chronod com.apple.newsd com.apple.weatherd com.apple.tipsd com.apple.gamed com.apple.homed com.apple.passd
  com.apple.navd com.apple.geod com.apple.CoreLocationAgent com.apple.notificationcenterui.agent
  # Contacts sync (contactsd itself stays), diagnostics, crash reporting, hardware we don't have
  com.apple.AddressBook.SourceSync com.apple.AddressBook.abd com.apple.AddressBook.AssistantService
  com.apple.metrickitd com.apple.diagnosticextensionsd com.apple.ReportCrash com.apple.spindump_agent
  com.apple.accessibility.heard com.apple.wifi.WiFiAgent com.apple.remindd com.apple.SafariBookmarksSyncAgent
)
system_jobs=(
  com.apple.analyticsd com.apple.audioanalyticsd com.apple.ecosystemanalyticsd com.apple.wifianalyticsd
  com.apple.osanalytics.osanalyticshelper com.apple.systemstats.analysis com.apple.systemstats.daily
  com.apple.systemstats.microstackshot_periodic com.apple.spindump com.apple.metadata.mds.spindump
  com.apple.PerfPowerServices com.apple.PerfPowerServicesExtended com.apple.perfpowermetricd
  com.apple.triald.system com.apple.modelmanagerd com.apple.contextstored
  com.apple.softwareupdated com.apple.mobile.softwareupdated com.apple.managedappdistributiond
  com.apple.gamepolicyd com.apple.findmymacd com.apple.findmymacmessenger com.apple.findmy.findmybeaconingd
  com.apple.icloud.findmydeviced com.apple.icloud.searchpartyd com.apple.backupd com.apple.backupd-helper
  com.apple.InstallerDiagnostics.installerdiagd com.apple.InstallerDiagnostics.installerdiagwatcher
  com.apple.wifip2pd com.apple.wifivelocityd com.apple.biometrickitd com.apple.inputanalyticsd com.apple.mediaanalysisd
)

# The App Store and Apple ID: kept on, and switched back on for
# runtimes trimmed before v8, which had them off.
store_user=(com.apple.appstoreagent com.apple.appstorecomponentsd com.apple.commerce com.apple.amsaccountsd
            com.apple.amsengagementd com.apple.identityservicesd com.apple.followupd com.apple.FollowUpUI)
for j in $store_user; do launchctl enable gui/$U/$j 2>/dev/null; done
for j in $user_jobs; do launchctl disable gui/$U/$j 2>/dev/null; done

# Interface work nobody sees: no animations, no transparency, no sleep of the display.
defaults write NSGlobalDomain NSAutomaticWindowAnimationsEnabled -bool false
defaults write NSGlobalDomain NSWindowResizeTime -float 0.001
defaults write com.apple.universalaccess reduceMotion -bool true 2>/dev/null
defaults write com.apple.universalaccess reduceTransparency -bool true 2>/dev/null
defaults write com.apple.dock autohide -bool true
defaults write com.apple.dock launchanim -bool false
defaults write com.apple.dock mineffect -string scale

# Nothing of macOS's own desktop may show up inside an app's window on Linux (LSM crops each
# window out of the runtime's screen): no desktop widgets, no "click wallpaper to reveal
# desktop" (a click in a window's transparent corner would slide every window away), no Stage
# Manager, no edge tiling, no hot corners (bottom-right opened Quick Note), no Tips banners.
defaults write com.apple.WindowManager StandardHideWidgets -bool true
defaults write com.apple.WindowManager StageManagerHideWidgets -bool true
defaults write com.apple.WindowManager EnableStandardClickToShowDesktop -bool false
defaults write com.apple.WindowManager GloballyEnabled -bool false
defaults write com.apple.WindowManager EnableTilingByEdgeDrag -bool false
defaults write com.apple.WindowManager EnableTopTilingByEdgeDrag -bool false
defaults write com.apple.WindowManager EnableTilingOptionAccelerator -bool false
for c in tl tr bl br; do defaults write com.apple.dock wvous-$c-corner -int 1; defaults write com.apple.dock wvous-$c-modifier -int 0; done
defaults write com.apple.dock show-recents -bool false
defaults write com.apple.finder CreateDesktop -bool false # no desktop icons
defaults write NSGlobalDomain NSQuitAlwaysKeepsWindows -bool false
# Don't reopen at login the apps that were open at shutdown: they'd pop up on the Linux
# desktop by themselves. Apps open when the user opens them.
defaults write com.apple.loginwindow TALLogoutSavesState -bool false
defaults write com.apple.loginwindow LoginwindowLaunchesRelaunchApps -bool false
find ~/Library/Preferences/ByHost -name "com.apple.loginwindow.*.plist" -delete 2>/dev/null
pkill -x Tips 2>/dev/null

# Batch every privileged launchctl, mdutil, defaults, pmset, and nvram call into a single sudo
# invocation instead of spawning sudo ~392 times (~30.6 s -> ~8.6 s on Tahoe).
sudo_stats=$(sudo /bin/zsh -s -- "$U" "$VERSION" "$STAMP" \
  "${(j: :)store_user}" "${(j: :)user_jobs}" "${(j: :)system_jobs}" <<'ROOT'
U="$1"; VERSION="$2"; STAMP="$3"
store_user=(${=4}); user_jobs=(${=5}); system_jobs=(${=6})

for j in $store_user; do launchctl enable user/$U/$j 2>/dev/null; done
launchctl enable system/com.apple.appstored 2>/dev/null

ok=0; refused=()
for j in $user_jobs; do
  launchctl disable user/$U/$j 2>/dev/null
  launchctl bootout gui/$U/$j 2>/dev/null; launchctl bootout user/$U/$j 2>/dev/null
  ok=$((ok + 1))
done
for j in $system_jobs; do
  if launchctl disable system/$j 2>/dev/null; then ok=$((ok + 1)); else refused+=$j; fi
  launchctl bootout system/$j 2>/dev/null
done

# Spotlight: stop indexing every volume (mds stays for apps that query metadata).
mdutil -a -i off >/dev/null 2>&1
# No automatic installs, no Time Machine prompts. Tahoe's per-user Setup Assistant asks "Update Mac
# Automatically" at every login while downloads are off, so record the answer "Only Download
# Automatically" (downloads on, installs off) and skip its screens through managed preferences.
defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticCheckEnabled -bool true
defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticDownload -bool true
defaults write /Library/Preferences/com.apple.SoftwareUpdate AutomaticallyInstallMacOSUpdates -bool false
defaults write /Library/Preferences/com.apple.SoftwareUpdate ConfigDataInstall -bool false
defaults write /Library/Preferences/com.apple.SoftwareUpdate CriticalUpdateInstall -bool false
# Modern macOS cfprefsd ignores `defaults write` into /Library/Managed Preferences (exiting 0
# without creating the plist), so write the XML plist directly.
mkdir -p "/Library/Managed Preferences"
cat > "/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>SkipSetupItems</key>
  <array>
    <string>Accessibility</string><string>Appearance</string><string>AppleID</string>
    <string>AppStore</string><string>Biometric</string><string>Diagnostics</string>
    <string>FileVault</string><string>iCloudDiagnostics</string><string>iCloudStorage</string>
    <string>Intelligence</string><string>Location</string><string>Privacy</string>
    <string>ScreenTime</string><string>Siri</string><string>SoftwareUpdate</string>
    <string>TermsOfAddress</string><string>TOS</string><string>TrueTone</string>
    <string>UnlockWithWatch</string><string>Wallpaper</string><string>Welcome</string>
  </array>
</dict>
</plist>
PLIST
chmod 644 "/Library/Managed Preferences/com.apple.SetupAssistant.managed.plist"
defaults write /Library/Preferences/com.apple.commerce AutoUpdate -bool false
defaults write /Library/Preferences/com.apple.TimeMachine DoNotOfferNewDisksForBackup -bool true 2>/dev/null
pmset -a displaysleep 0 sleep 0 disksleep 0 powernap 0 >/dev/null 2>&1
# No startup chime when the runtime boots (OpenCore and macOS both honour StartupMute); app
# sound is unaffected.
nvram StartupMute=%01 2>/dev/null
# Make the override database reach the disk before stamping or powering the runtime off.
sync; sleep 1; sync
mkdir -p /Library/LSM && echo "$VERSION" > "$STAMP" && sync
printf '%s\t%s\n' "$ok" "${refused[*]}"
ROOT
)
sudo_rc=$?
if (( sudo_rc != 0 )) || [[ "$sudo_stats" != <->$'\t'* ]]; then
  echo "trim: v$VERSION failed, will retry on the next start"
  exit 1
fi
ok="${sudo_stats%%$'\t'*}"
refused_str="${sudo_stats#*$'\t'}"

killall Dock Finder NotificationCenter WindowManager tipsd chronod 2>/dev/null
on=$(launchctl print-disabled gui/$U 2>/dev/null | grep -c '=> disabled')
echo "trim: v$VERSION applied ($ok jobs off, $on disabled in the session)"
[[ -n "$refused_str" ]] && echo "trim: SIP kept: $refused_str"
exit 0
