// SPDX-FileCopyrightText: 2026 BH2VOQ <https://github.com/BH2VOQ>
// SPDX-License-Identifier: GPL-3.0-or-later
//
// RLPWorkbenchViewController.mm — 专业数字音乐台（ui_studio 对齐）
//
// 布局结构：
//   顶部：当前曲目 / 源与输出规格 + 三摘要信号链 + 「本次播放路径…」详情入口 + 7 节点信号链
//   页签：播放台 | EQ 调音台 | 音质监控（主体单层滚动，切换页签不重启播放）
//   播放台：A-D 固定工具区 + /api/profiles 配置档 + PCM / DSD / 输出三列机架（基础直达、高级按区展开）
//   EQ 调音台：嵌入 RLPEqualizerView（推子板 + 单段检查器 + OPRA）
//   音质监控：仅显示实际 /api/status 字段，无值 N/A
#import "RLPWorkbenchViewController.h"
#import "RLPWorkbench.h"
#import "RLPCoreClient.h"
#import "RLPModels.h"
#import "RLPEqualizerView.h"
#import "RLPSupport.h"
#import "RLPTheme.h"
#import "RLPSignalChain.h"

static NSString *const kABSlotsKey = @"RLPWorkbenchABSlots";
static NSString *const kMonMasterKey = @"RLPWorkbenchMonitorEnabled";
static const NSInteger kABSlotCount = 4;

@interface RLPFilterDetailPlot : NSView
@property (nonatomic, copy) NSArray<NSArray<NSNumber *> *> *series;
@end

@implementation RLPFilterDetailPlot
- (void)drawRect:(NSRect)dirty {
    [super drawRect:dirty];
    if (self.series.count < 2) return;
    RLPTheme *theme = [RLPTheme current];
    NSRect graph = NSMakeRect(46, 22, NSWidth(self.bounds) - 54, NSHeight(self.bounds) - 30);
    if (NSWidth(graph) <= 0 || NSHeight(graph) <= 0) return;
    double xmin = [self.series.firstObject[0] doubleValue], xmax = [self.series.lastObject[0] doubleValue];
    double ymin = [self.series.firstObject[1] doubleValue], ymax = ymin;
    for (NSArray<NSNumber *> *point in self.series) {
        ymin = fmin(ymin, point[1].doubleValue);
        ymax = fmax(ymax, point[1].doubleValue);
    }
    if (xmax <= xmin) return;
    // Reserve a visible vertical span even for a flat passband or constant group delay.
    if (ymax - ymin < .01) {
        const double center = (ymax + ymin) / 2;
        ymin = center - .005;
        ymax = center + .005;
    }
    [theme.line setStroke];
    [NSBezierPath strokeRect:graph];
    NSDictionary *attrs = @{NSFontAttributeName: [NSFont monospacedDigitSystemFontOfSize:9 weight:NSFontWeightRegular],
                            NSForegroundColorAttributeName: theme.text2};
    [[NSString stringWithFormat:@"%.4g", ymin] drawAtPoint:NSMakePoint(0, NSMinY(graph)) withAttributes:attrs];
    [[NSString stringWithFormat:@"%.4g", ymax] drawAtPoint:NSMakePoint(0, NSMaxY(graph) - 11) withAttributes:attrs];
    [[NSString stringWithFormat:@"%.4g", xmin] drawAtPoint:NSMakePoint(NSMinX(graph), 5) withAttributes:attrs];
    NSString *last = [NSString stringWithFormat:@"%.4g", xmax];
    [last drawAtPoint:NSMakePoint(NSMaxX(graph) - [last sizeWithAttributes:attrs].width, 5) withAttributes:attrs];

    NSBezierPath *path = [NSBezierPath bezierPath];
    for (NSArray<NSNumber *> *point in self.series) {
        NSPoint p = NSMakePoint(NSMinX(graph) + (point[0].doubleValue - xmin) / (xmax - xmin) * NSWidth(graph),
                               NSMinY(graph) + (point[1].doubleValue - ymin) / (ymax - ymin) * NSHeight(graph));
        if (path.elementCount == 0) [path moveToPoint:p]; else [path lineToPoint:p];
    }
    [theme.accent setStroke];
    path.lineWidth = 1.4;
    [path stroke];
}
@end

static NSString *RLPWorkbenchStatusPath(NSDictionary * _Nullable st) {
    if (![st isKindOfClass:[NSDictionary class]]) return @"";
    for (NSString *key in @[@"current", @"currentPath", @"path", @"file"]) {
        id v = st[key];
        if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
            return (NSString *)v;
        }
    }
    return @"";
}

static NSString *RLPWorkbenchStatusString(NSDictionary * _Nullable st, NSArray<NSString *> *keys) {
    if (![st isKindOfClass:[NSDictionary class]]) return @"";
    for (NSString *k in keys) {
        id v = st[k];
        if ([v isKindOfClass:[NSString class]] && [(NSString *)v length] > 0) {
            return (NSString *)v;
        }
    }
    return @"";
}

@interface RLPWorkbenchCoverImageView : RLPCoverImageView
@property (nonatomic, assign) BOOL showsPlaceholder;
@end

@implementation RLPWorkbenchCoverImageView
- (NSSize)intrinsicContentSize { return NSZeroSize; }
- (BOOL)wantsUpdateLayer { return NO; }
- (void)setShowsPlaceholder:(BOOL)showsPlaceholder {
    if (_showsPlaceholder == showsPlaceholder) return;
    _showsPlaceholder = showsPlaceholder;
    self.needsDisplay = YES;
}
- (void)drawRect:(NSRect)dirtyRect {
    if (self.showsPlaceholder) return;
    [super drawRect:dirtyRect];
}
@end

static BOOL RLPWorkbenchAutoAnlEnabled(NSDictionary * _Nullable settings) {
    id v = [settings isKindOfClass:[NSDictionary class]] ? settings[@"autoanl"] : nil;
    if ([v isKindOfClass:[NSString class]]) {
        NSString *sv = [(NSString *)v lowercaseString];
        return ([sv isEqualToString:@"1"] || [sv isEqualToString:@"true"]);
    }
    if ([v isKindOfClass:[NSNumber class]]) return [(NSNumber *)v boolValue];
    return NO;
}

static NSString *RLPWorkbenchBiText(NSString *zh, NSString *en) {
    NSString *tr = RLPTr(zh);
    if (![tr isEqualToString:zh]) return tr;
    return [[RLPLanguage() lowercaseString] hasPrefix:@"en"] ? en : zh;
}

static void RLPWorkbenchMakePopupTruncate(NSPopUpButton * _Nullable pop) {
    if (!pop) return;
    if ([pop.cell isKindOfClass:[NSPopUpButtonCell class]]) {
        ((NSPopUpButtonCell *)pop.cell).lineBreakMode = NSLineBreakByTruncatingTail;
    }
    [pop setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
}

static NSString *RLPWorkbenchTrimStr(id _Nullable v) {
    if (![v isKindOfClass:[NSString class]]) return @"";
    return [(NSString *)v stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
}

static NSArray<NSDictionary<NSString *, NSString *> *> *RLPWorkbenchNormalizeUpnpDevices(NSArray * _Nullable rawDevices) {
    if (![rawDevices isKindOfClass:[NSArray class]]) return @[];
    NSMutableArray<NSDictionary<NSString *, NSString *> *> *out = [NSMutableArray array];
    NSMutableSet<NSString *> *seenIds = [NSMutableSet set];
    for (id item in rawDevices) {
        if (![item isKindOfClass:[NSDictionary class]]) continue;
        NSDictionary *d = (NSDictionary *)item;
        NSString *location = RLPWorkbenchTrimStr(d[@"location"]);
        NSString *rawId = RLPWorkbenchTrimStr(d[@"id"]);
        NSString *friendly = RLPWorkbenchTrimStr(d[@"friendlyName"]);
        NSString *name = RLPWorkbenchTrimStr(d[@"name"]);
        NSString *host = RLPWorkbenchTrimStr(d[@"host"]);
        NSString *model = RLPWorkbenchTrimStr(d[@"model"]);
        NSString *kind = [RLPWorkbenchTrimStr(d[@"kind"]) lowercaseString];
        NSString *devId = location.length ? location
                        : (rawId.length ? rawId
                        : (friendly.length ? friendly
                        : (name.length ? name : host)));
        if (!devId.length || [seenIds containsObject:devId]) continue;
        [seenIds addObject:devId];

        NSString *baseName = friendly.length ? friendly
                           : (name.length ? name
                           : (host.length ? host : RLPTr(@"未知设备")));
        if ([devId hasPrefix:@"airplay://"] && !kind.length) kind = @"airplay";
        else if (!kind.length) kind = @"upnp";
        NSString *tag = [kind isEqualToString:@"airplay"] ? @"AirPlay" : @"UPnP";
        NSString *prefixed = ([baseName hasPrefix:@"[UPnP]"] || [baseName hasPrefix:@"[AirPlay]"])
            ? baseName
            : [NSString stringWithFormat:@"[%@] %@", tag, baseName];
        NSString *displayName = prefixed;
        if (model.length && ![baseName isEqualToString:model] && [model rangeOfString:baseName].location == NSNotFound &&
            ![kind isEqualToString:@"airplay"]) {
            displayName = [NSString stringWithFormat:@"%@ (%@)", prefixed, model];
        }
        [out addObject:@{
            @"id": devId,
            @"name": displayName,
            @"shortName": baseName,
            @"kind": kind,
            @"host": host,
            @"model": model,
        }];
    }
    return out;
}

@interface RLPWorkbenchViewController () <NSTableViewDataSource, NSTableViewDelegate>
@property (nonatomic, strong) NSPopover *filterDetailPopover;
@property (nonatomic, strong) NSTextField *filterDetailSummary;
@property (nonatomic, copy) NSArray<RLPFilterDetailPlot *> *filterDetailPlots;
@property (nonatomic) NSUInteger filterDetailSequence;
@property (nonatomic, strong) NSScrollView *scroll;
@property (nonatomic, strong) NSStackView *stack;

// 页头与顶部状态
@property (nonatomic, strong) NSTextField *headerTitle;
@property (nonatomic, strong) NSTextField *headerSubtitle;
@property (nonatomic, strong) NSTextField *statusMessage;
@property (nonatomic, strong) RLPWorkbenchCoverImageView *trackCover;
@property (nonatomic, strong) NSImageView *trackCoverPlaceholder;
@property (nonatomic, strong) NSImage *trackCoverPlaceholderImage;
@property (nonatomic, strong) NSLayoutConstraint *trackCoverWidthConstraint;
@property (nonatomic, strong) NSLayoutConstraint *trackCoverHeightConstraint;
@property (nonatomic, strong) NSLayoutConstraint *trackPlaceholderWidthConstraint;
@property (nonatomic, strong) NSLayoutConstraint *trackPlaceholderHeightConstraint;
@property (nonatomic, copy, nullable) NSString *trackCoverKey;
@property (nonatomic, assign) NSUInteger trackCoverSeq;
@property (nonatomic, assign) BOOL trackCoverInFlight;
@property (nonatomic, strong) NSTextField *trackTitle;
@property (nonatomic, strong) NSTextField *trackSub;
@property (nonatomic, strong) NSTextField *heroSpecLabel;
@property (nonatomic, strong) NSButton *trackPlayBtn;
@property (nonatomic, strong) NSStackView *topDeviceBar;
@property (nonatomic, strong) NSTextField *topBackendLabel;
@property (nonatomic, strong) NSSegmentedControl *topBackendSeg;
@property (nonatomic, strong) NSButton *topHogCheck;
@property (nonatomic, strong) NSTextField *topDeviceLabel;
@property (nonatomic, strong) NSPopUpButton *topDevicePopup;
@property (nonatomic, strong) NSButton *topDeviceRefreshBtn;
@property (nonatomic, strong) NSView *chainCard;
@property (nonatomic, strong) NSStackView *sigSummaryBox;
@property (nonatomic, strong) NSTextField *sigSrc;
@property (nonatomic, strong) NSTextField *sigDsp;
@property (nonatomic, strong) NSTextField *sigOut;
@property (nonatomic, strong) NSMutableArray<NSTextField *> *headerLabels;

// 信号链（保留 7 节点与详情弹窗，窄宽 4+3 响应）
@property (nonatomic, strong) NSStackView *chainContainer;
@property (nonatomic, strong) NSStackView *chainRow;
@property (nonatomic, strong) NSStackView *chainRow2;
@property (nonatomic, strong) NSMutableArray<NSView *> *chainNodeList;
@property (nonatomic, assign) BOOL chainCompact;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSView *> *chainNodes;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSTextField *> *chainValues;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSButton *> *chainHits;
@property (nonatomic, strong) NSTextField *pipelineStageLine;
@property (nonatomic, strong) NSTextField *bpLine;

// 三页签
@property (nonatomic, copy) NSString *activeTab;
@property (nonatomic, strong) NSSegmentedControl *tabControl;
@property (nonatomic, strong) NSButton *tabBtnAB;
@property (nonatomic, strong) NSButton *tabBtnEQ;
@property (nonatomic, strong) NSButton *tabBtnMonitor;
@property (nonatomic, strong) NSStackView *panelAB;
@property (nonatomic, strong) NSStackView *panelEQ;
@property (nonatomic, strong) NSStackView *panelMonitor;

// A-D 对比槽
@property (nonatomic, strong) NSMutableArray<NSDictionary *> *abSlots;
@property (nonatomic, strong) NSMutableArray<NSButton *> *abButtons;
@property (nonatomic, strong) NSMutableArray<NSTextField *> *abSummaries;
@property (nonatomic, assign) NSInteger abActive;
@property (nonatomic, assign) NSInteger abPickedSlot;
@property (nonatomic, assign) NSInteger abPendingPickSlot;
@property (nonatomic, assign) BOOL inABPickPost;
@property (nonatomic, assign) NSUInteger abPickSeq;

// U16 命名配置档（/api/profiles，收拢为入口 + 同层折叠面板）
@property (nonatomic, strong) NSMutableArray<NSDictionary *> *profiles;
@property (nonatomic, copy) NSString *profileActive;
@property (nonatomic, strong) NSTableView *profileTable;
@property (nonatomic, strong) NSScrollView *profileScroll;
@property (nonatomic, strong) NSLayoutConstraint *profileScrollHeight;
@property (nonatomic, strong) NSTextField *profileStatus;
@property (nonatomic, strong) NSButton *profileToggleButton;
@property (nonatomic, strong) NSStackView *profilePanelBox;
@property (nonatomic, assign) BOOL profilePanelExpanded;
@property (nonatomic, strong) NSButton *profileSaveButton;
@property (nonatomic, strong) NSButton *profileApplyButton;
@property (nonatomic, strong) NSButton *profileDeleteButton;

// 响应式机架（宽窗 3 列，中窄 2+1 列，极窄 1 列）
@property (nonatomic, strong) NSStackView *rackHeaderRow;
@property (nonatomic, strong) NSStackView *rackStack;
@property (nonatomic, strong) NSStackView *rackRow1;
@property (nonatomic, strong) NSStackView *rackRow2;
@property (nonatomic, assign) NSInteger rackColumns;
@property (nonatomic, strong) NSView *rackPCM;
@property (nonatomic, strong) NSView *rackDSD;
@property (nonatomic, strong) NSView *rackOutput;
@property (nonatomic, strong) NSMutableArray<NSLayoutConstraint *> *rackWidthConstraints;

// PCM 列控件（保留测试所需的 filterQuick/filterAll/phaseSeg/filterSearch）
@property (nonatomic, strong) NSSegmentedControl *pcmSlotSeg;
@property (nonatomic, strong) NSStackView *filterQuick;
@property (nonatomic, strong) NSStackView *filterQuickRow1;
@property (nonatomic, strong) NSStackView *filterQuickRow2;
@property (nonatomic, strong) NSPopUpButton *filterAll;
@property (nonatomic, strong) NSSegmentedControl *phaseSeg;
@property (nonatomic, strong) NSSearchField *filterSearch;
@property (nonatomic, copy) NSString *filterQuery;
@property (nonatomic, assign) BOOL editingNxFilter;
@property (nonatomic, strong) NSTextField *pcmSlotsSummary;
@property (nonatomic, strong) NSTextField *filterOverrideLabel;
@property (nonatomic, strong) NSButton *filterResetButton;
@property (nonatomic, strong) NSButton *twoStageCheck;
@property (nonatomic, strong) NSPopUpButton *shaperPopup;
// PCM 高级折叠
@property (nonatomic, strong) NSButton *pcmAdvToggle;
@property (nonatomic, strong) NSStackView *pcmAdvBox;
@property (nonatomic, assign) BOOL pcmAdvExpanded;
@property (nonatomic, strong) NSPopUpButton *phaseOverridePopup;
@property (nonatomic, strong) NSPopUpButton *tapsPopup;
@property (nonatomic, strong) NSPopUpButton *attenPopup;
@property (nonatomic, strong) NSPopUpButton *transitionPopup;
@property (nonatomic, strong) NSButton *ispCheck;

// DSD 列控件
@property (nonatomic, strong) NSPopUpButton *sdmFilt1Popup;
@property (nonatomic, strong) NSPopUpButton *sdmFiltNxPopup;
@property (nonatomic, strong) NSPopUpButton *modFamilyPopup;
@property (nonatomic, strong) NSPopUpButton *modOrderPopup;
// DSD 高级折叠
@property (nonatomic, strong) NSButton *dsdAdvToggle;
@property (nonatomic, strong) NSStackView *dsdAdvBox;
@property (nonatomic, assign) BOOL dsdAdvExpanded;
@property (nonatomic, strong) NSButton *directSdmCheck;
@property (nonatomic, strong) NSPopUpButton *modCutPopup;
@property (nonatomic, strong) NSPopUpButton *ahmBitsPopup;
@property (nonatomic, strong) NSPopUpButton *dsdKindPopup;
@property (nonatomic, strong) NSPopUpButton *dsdConvPopup;
@property (nonatomic, strong) NSButton *dsd2StageCheck;

// 输出列控件
@property (nonatomic, strong) NSSegmentedControl *dsdSeg;
@property (nonatomic, strong) NSPopUpButton *ratePopup;
@property (nonatomic, strong) NSPopUpButton *rateFamilyPopup;
@property (nonatomic, strong) NSPopUpButton *devicePopup;
@property (nonatomic, strong) NSLayoutConstraint *devicePopupWidthConstraint;
@property (nonatomic, strong) NSStackView *upnpWrap;
@property (nonatomic, strong) NSLayoutConstraint *upnpWrapWidthConstraint;
@property (nonatomic, strong) NSTextField *upnpLabel;
@property (nonatomic, strong) NSPopUpButton *upnpDevicePopup;
@property (nonatomic, strong) NSButton *upnpScanBtn;
@property (nonatomic, strong) NSTextField *upnpStatusLabel;
@property (nonatomic, strong) NSPopUpButton *backendPopup;
@property (nonatomic, strong) NSButton *hogCheck;
// 输出高级折叠（保留 wb.more.toggle 兼容测试）
@property (nonatomic, strong) NSButton *moreToggle;
@property (nonatomic, strong) NSStackView *outputAdvBox;
@property (nonatomic, assign) BOOL outputAdvExpanded;
@property (nonatomic, strong) NSPopUpButton *bitsPopup;
@property (nonatomic, strong) NSPopUpButton *bufferPopup;
@property (nonatomic, strong) NSPopUpButton *channelsPopup;
@property (nonatomic, strong) NSButton *loudnessCheck;
@property (nonatomic, strong) NSPopUpButton *rgModePopup;
@property (nonatomic, strong) NSButton *irGpuCheck;

// 播放台快捷 EQ 入口
@property (nonatomic, strong) NSButton *quickEqBypassCheck;
@property (nonatomic, strong) NSPopUpButton *quickEqPresetPopup;
@property (nonatomic, strong) NSTextField *quickEqStatusLabel;
@property (nonatomic, strong) NSButton *quickEqOpenBtn;

// EQ 页签
@property (nonatomic, strong) NSPopUpButton *eqPresetPopup;
@property (nonatomic, copy) NSArray<NSString *> *eqPresetNames;
@property (nonatomic, strong) NSTextField *eqExtLabel;
@property (nonatomic, assign) BOOL peqBypassed;
@property (nonatomic, strong) RLPEqualizerView *eqView;
@property (nonatomic, strong) NSLayoutConstraint *eqHeightConstraint;

// A/B 响应式网格
@property (nonatomic, strong) NSStackView *abGridStack;
@property (nonatomic, strong) NSStackView *abRow1;
@property (nonatomic, strong) NSStackView *abRow2;
@property (nonatomic, strong) NSMutableArray<NSView *> *abSlotCards;
@property (nonatomic, assign) BOOL abCompact;

// 音质监控页签（分析总开关 / 自动分析 / 重试 / 三摘要 + /api/status 遥测）
@property (nonatomic, strong) NSButton *monMasterCheck;
@property (nonatomic, strong) NSButton *monAutoCheck;
@property (nonatomic, strong) NSButton *monRetryBtn;
@property (nonatomic, strong) NSTextField *monCueNote;
@property (nonatomic, strong) NSStackView *monAnlCard;
@property (nonatomic, strong) NSTextField *monDynValue;
@property (nonatomic, strong) NSTextField *monQualValue;
@property (nonatomic, strong) NSTextField *monFakeValue;
@property (nonatomic, strong) NSTextField *monAnlStatus;
@property (nonatomic, assign) BOOL monMasterEnabled;
@property (nonatomic, copy) NSDictionary *anlHealth;
@property (nonatomic, copy) NSString *anlError;
@property (nonatomic, copy) NSString *anlPath;
@property (nonatomic, copy) NSString *anlAutoDonePath;
@property (nonatomic, assign) BOOL anlBusy;
@property (nonatomic, assign) NSUInteger anlSeq;
@property (nonatomic, strong) NSStackView *monitorRowsStack;
@property (nonatomic, strong) NSMutableDictionary<NSString *, NSTextField *> *monitorValueLabels;
@property (nonatomic, strong) NSMutableArray<void (^)(void)> *langUpdaters;

// 数据与乱序序号
@property (nonatomic, copy) NSDictionary *settings;
@property (nonatomic, copy) NSArray<NSDictionary *> *filters;
@property (nonatomic, copy) NSArray<NSDictionary *> *devices;
@property (nonatomic, copy) NSArray<NSDictionary<NSString *, NSString *> *> *upnpDevices;
@property (nonatomic, copy) NSArray<NSNumber *> *rates;
@property (nonatomic, copy) NSDictionary *status;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) NSTimer *poll;
@property (nonatomic, assign) NSUInteger settingsSeq;
@property (nonatomic, assign) NSUInteger statusSeq;
@property (nonatomic, assign) NSUInteger filtersSeq;
@property (nonatomic, assign) NSUInteger ratesSeq;
@property (nonatomic, assign) NSUInteger devicesSeq;
@property (nonatomic, assign) NSUInteger deviceWriteSeq;
@property (nonatomic, assign) NSUInteger upnpDevicesSeq;
@property (nonatomic, assign) NSUInteger upnpWriteSeq;
@property (nonatomic, assign) BOOL upnpDevicesLoaded;
@property (nonatomic, assign) BOOL upnpDiscovering;
@property (nonatomic, assign) BOOL upnpDiscoveryFailed;
@property (nonatomic, copy, nullable) NSString *upnpHint;
@property (nonatomic, copy, nullable) NSString *pendingBackend;
@property (nonatomic, assign) NSUInteger backendWriteSeq;
@property (nonatomic, assign) NSUInteger profilesSeq;
@property (nonatomic, assign) NSUInteger signalSeq;
@property (nonatomic, assign) NSUInteger peqReadSeq;
@property (nonatomic, assign) NSUInteger peqWriteSeq;
@property (nonatomic, assign) NSUInteger peqWriteInFlight;
@property (nonatomic, assign) BOOL statusInFlight;
@property (nonatomic, assign) BOOL viewDisappeared;

- (NSString *)str:(NSString *)key def:(NSString *)def;
- (void)postSettings:(NSDictionary<NSString *, NSString *> *)kv;
- (void)applySettingsPayload:(NSDictionary *)kv forSeq:(NSUInteger)seq;
- (void)applyStatusPayload:(NSDictionary *)st forSeq:(NSUInteger)seq;
- (void)selectStudioTab:(NSString *)tab;
- (void)reloadSettings;
- (void)reloadRates;
- (void)reloadStatus;
- (void)reloadFilters;
- (void)reloadDevices;
- (void)applyDevicesPayload:(nullable NSDictionary *)json forSeq:(NSUInteger)seq;
- (void)populateDevicePopups;
- (void)syncDeviceSelectionOnly;
- (BOOL)isUpnpBackend;
- (NSString *)currentEffectiveBackend;
- (void)reloadUpnpDevicesForce:(BOOL)force;
- (void)applyUpnpDevicesPayload:(nullable NSDictionary *)json forSeq:(NSUInteger)seq;
- (void)populateUpnpPopups;
- (void)syncUpnpSelectionOnly;
- (void)refreshUpnpStatusText;
- (void)reloadAll;
- (void)refreshChain;
- (void)refreshAB;
- (void)reloadProfiles;
- (void)refreshProfileStatus;
- (NSDictionary *)selectedProfile;
- (void)rebuildFilterControls;
- (void)reloadEqPresets;
- (void)syncPhaseSeg;
- (void)syncOutputControls;
- (void)syncAllControlsFromSettings;
- (NSDictionary *)currentDeviceDict;
- (NSTextField *)inlineLabel:(NSString *)text;
- (NSView *)cardWithIdentifier:(NSString *)ident;
- (NSTextField *)sectionTitle:(NSString *)text;
- (void)addFullWidth:(NSView *)v toStack:(NSStackView *)target height:(CGFloat)h;
- (void)refreshTrackCard;
- (void)refreshMonitor;
@end

@implementation RLPWorkbenchViewController

- (instancetype)init {
    self = [super initWithTitle:RLPTr(@"专业工作台")];
    if (self) {
        _activeTab = @"ab";
        _chainNodeList = [NSMutableArray array];
        _chainNodes = [NSMutableDictionary dictionary];
        _chainValues = [NSMutableDictionary dictionary];
        _chainHits = [NSMutableDictionary dictionary];
        _headerLabels = [NSMutableArray array];
        _abButtons = [NSMutableArray array];
        _abSummaries = [NSMutableArray array];
        _abActive = -1;
        _abPickedSlot = -1;
        _abPendingPickSlot = -1;
        _abSlots = [NSMutableArray array];
        _profiles = [NSMutableArray array];
        _profileActive = @"";
        _upnpDevices = @[];
        _rackWidthConstraints = [NSMutableArray array];
        _monitorValueLabels = [NSMutableDictionary dictionary];
        _langUpdaters = [NSMutableArray array];
        NSUserDefaults *ud = [NSUserDefaults standardUserDefaults];
        _monMasterEnabled = ([ud objectForKey:kMonMasterKey] == nil) ? YES : [ud boolForKey:kMonMasterKey];
        NSArray *saved = [ud arrayForKey:kABSlotsKey];
        for (NSInteger i = 0; i < kABSlotCount; ++i) {
            NSDictionary *s = (i < (NSInteger)saved.count && [saved[i] isKindOfClass:[NSDictionary class]]) ? saved[i] : @{};
            [_abSlots addObject:s];
        }
    }
    return self;
}

- (void)buildContent {
    NSView *host = self.contentView;
    self.scroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    self.scroll.drawsBackground = NO;
    self.scroll.hasVerticalScroller = YES;
    self.scroll.autohidesScrollers = YES;
    self.scroll.translatesAutoresizingMaskIntoConstraints = NO;
    [host addSubview:self.scroll];

    self.stack = [[NSStackView alloc] initWithFrame:NSZeroRect];
    self.stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.stack.alignment = NSLayoutAttributeLeading;
    self.stack.spacing = 12;
    self.stack.edgeInsets = NSEdgeInsetsMake(6, 20, 20, 20);
    self.stack.detachesHiddenViews = YES;
    self.stack.translatesAutoresizingMaskIntoConstraints = NO;
    self.scroll.documentView = self.stack;

    NSLayoutConstraint *stackW = [self.stack.widthAnchor constraintEqualToAnchor:self.scroll.contentView.widthAnchor];
    stackW.priority = 450; // 低于 NSLayoutPriorityWindowSizeStayPut(500)，允许窗口缩窄后由 viewWillLayout 切竖排
    [NSLayoutConstraint activateConstraints:@[
        [self.scroll.leadingAnchor constraintEqualToAnchor:host.leadingAnchor],
        [self.scroll.trailingAnchor constraintEqualToAnchor:host.trailingAnchor],
        [self.scroll.topAnchor constraintEqualToAnchor:host.topAnchor],
        [self.scroll.bottomAnchor constraintEqualToAnchor:host.bottomAnchor],
        [self.stack.leadingAnchor constraintEqualToAnchor:self.scroll.contentView.leadingAnchor],
        [self.stack.topAnchor constraintEqualToAnchor:self.scroll.contentView.topAnchor],
        stackW,
    ]];

    [self buildHeader];
    [self buildTrackAndSignalHeader];
    [self buildTabBar];
    [self buildPanels];
    [self selectStudioTab:@"ab"];
    [self updateRackOrientation];

    self.view.postsFrameChangedNotifications = YES;
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onViewFrameChanged:)
                                                 name:NSViewFrameDidChangeNotification
                                               object:self.view];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onExternalSettingsChanged:)
                                                 name:RLPSettingsChangedNotification
                                               object:nil];
}

- (void)dealloc {
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)onExternalSettingsChanged:(NSNotification *)note {
    if (note.object == self) return;
    if (![RLPCoreClient shared].started) return;
    [self reloadSettings];
    [self reloadEqPresets];
    [self.eqView reload];
}

- (void)onViewFrameChanged:(NSNotification *)note {
    (void)note;
    [self updateRackOrientation];
}

- (CGFloat)responsiveReferenceWidth {
    const CGFloat viewW = self.view.bounds.size.width;
    const CGFloat winW = self.view.window ? self.view.window.frame.size.width : 0.0;
    return MAX(viewW, winW);
}

- (void)updateRackOrientation {
    const CGFloat w = self.view.bounds.size.width;
    const CGFloat refW = [self responsiveReferenceWidth];
    const CGFloat coverSide = (refW >= 1140.0) ? 116.0 : 96.0;
    const CGFloat phSide = (refW >= 1140.0) ? 40.0 : 34.0;
    if (self.trackCoverWidthConstraint && self.trackCoverWidthConstraint.constant != coverSide) {
        self.trackCoverWidthConstraint.constant = coverSide;
        self.trackCoverHeightConstraint.constant = coverSide;
    }
    if (self.trackPlaceholderWidthConstraint && self.trackPlaceholderWidthConstraint.constant != phSide) {
        self.trackPlaceholderWidthConstraint.constant = phSide;
        self.trackPlaceholderHeightConstraint.constant = phSide;
    }

    if (self.rackStack && self.rackRow1 && self.rackRow2 && self.rackPCM && self.rackDSD && self.rackOutput) {
        NSInteger wantCols = 3;
        if (w > 1.0 && w < 620.0) wantCols = 1;
        else if (w > 1.0 && w < 940.0) wantCols = 2;
        if (wantCols != self.rackColumns) {
            self.rackColumns = wantCols;
            for (NSView *col in @[self.rackPCM, self.rackDSD, self.rackOutput]) [col removeFromSuperview];
            if (wantCols == 1) {
                self.rackRow1.orientation = NSUserInterfaceLayoutOrientationVertical;
                self.rackRow1.distribution = NSStackViewDistributionFill;
                self.rackRow1.alignment = NSLayoutAttributeLeading;
                [self.rackRow1 addArrangedSubview:self.rackPCM];
                [self.rackRow1 addArrangedSubview:self.rackDSD];
                [self.rackRow1 addArrangedSubview:self.rackOutput];
                self.rackRow2.hidden = YES;
                for (NSLayoutConstraint *c in self.rackWidthConstraints) c.active = YES;
            } else if (wantCols == 2) {
                self.rackRow1.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                self.rackRow1.distribution = NSStackViewDistributionFillEqually;
                self.rackRow1.alignment = NSLayoutAttributeTop;
                [self.rackRow1 addArrangedSubview:self.rackPCM];
                [self.rackRow1 addArrangedSubview:self.rackDSD];
                [self.rackRow2 addArrangedSubview:self.rackOutput];
                self.rackRow2.hidden = NO;
                for (NSLayoutConstraint *c in self.rackWidthConstraints) c.active = NO;
            } else {
                self.rackRow1.orientation = NSUserInterfaceLayoutOrientationHorizontal;
                self.rackRow1.distribution = NSStackViewDistributionFillEqually;
                self.rackRow1.alignment = NSLayoutAttributeTop;
                [self.rackRow1 addArrangedSubview:self.rackPCM];
                [self.rackRow1 addArrangedSubview:self.rackDSD];
                [self.rackRow1 addArrangedSubview:self.rackOutput];
                self.rackRow2.hidden = YES;
                for (NSLayoutConstraint *c in self.rackWidthConstraints) c.active = NO;
            }
        }
    }
    if (self.chainRow && self.chainRow2 && self.chainNodeList.count == 7) {
        const BOOL narrowChain = (w > 1.0 && w < 900.0);
        if (narrowChain != self.chainCompact) {
            self.chainCompact = narrowChain;
            for (NSView *n in self.chainNodeList) [n removeFromSuperview];
            if (narrowChain) {
                for (NSUInteger i = 0; i < 4; ++i) [self.chainRow addArrangedSubview:self.chainNodeList[i]];
                for (NSUInteger i = 4; i < 7; ++i) [self.chainRow2 addArrangedSubview:self.chainNodeList[i]];
                self.chainRow2.hidden = NO;
            } else {
                for (NSView *n in self.chainNodeList) [self.chainRow addArrangedSubview:n];
                self.chainRow2.hidden = YES;
            }
        }
    }
    if (self.abRow1 && self.abRow2 && self.abSlotCards.count == 4) {
        const BOOL compact = (w > 1.0 && w < 860.0);
        if (compact != self.abCompact) {
            self.abCompact = compact;
            for (NSView *c in self.abSlotCards) {
                [c removeFromSuperview];
            }
            if (compact) {
                [self.abRow1 addArrangedSubview:self.abSlotCards[0]];
                [self.abRow1 addArrangedSubview:self.abSlotCards[1]];
                [self.abRow2 addArrangedSubview:self.abSlotCards[2]];
                [self.abRow2 addArrangedSubview:self.abSlotCards[3]];
                self.abRow2.hidden = NO;
            } else {
                for (NSView *c in self.abSlotCards) [self.abRow1 addArrangedSubview:c];
                self.abRow2.hidden = YES;
            }
        }
    }
}

- (void)viewWillLayout {
    [super viewWillLayout];
    [self updateRackOrientation];
}

#pragma mark - 顶部：标题 + 独立 Hero 卡（大封面/曲目/规格/设备切换）+ 独立信号链卡

- (void)buildHeader {
    RLPTheme *t = [RLPTheme current];
    NSStackView *row = [[NSStackView alloc] init];
    row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row.alignment = NSLayoutAttributeBottom;
    row.spacing = 12;
    row.translatesAutoresizingMaskIntoConstraints = NO;

    NSStackView *left = [[NSStackView alloc] init];
    left.orientation = NSUserInterfaceLayoutOrientationVertical;
    left.alignment = NSLayoutAttributeLeading;
    left.spacing = 3;
    [left setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.headerTitle = RLPLabel(RLPTr(@"数字音乐台"), t.display, t.hero);
    self.headerTitle.tag = 0;
    self.headerTitle.maximumNumberOfLines = 1;
    self.headerTitle.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.headerTitle setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.headerSubtitle = RLPLabel(RLPTr(@"微调每一组声音，随时对比同一片段"), t.body, t.mut);
    self.headerSubtitle.tag = 1;
    self.headerSubtitle.maximumNumberOfLines = 1;
    self.headerSubtitle.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.headerSubtitle setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [left addArrangedSubview:self.headerTitle];
    [left addArrangedSubview:self.headerSubtitle];

    self.statusMessage = RLPLabel(@"", t.small, t.mut);
    self.statusMessage.identifier = @"wb.message";
    self.statusMessage.alignment = NSTextAlignmentRight;
    self.statusMessage.maximumNumberOfLines = 1;
    self.statusMessage.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.statusMessage setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [row addArrangedSubview:left];
    [row addArrangedSubview:[[NSView alloc] init]];
    [row addArrangedSubview:self.statusMessage];
    [self.headerLabels addObjectsFromArray:@[self.headerTitle, self.headerSubtitle]];
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        s.headerTitle.stringValue = RLPTr(@"数字音乐台");
        s.headerSubtitle.stringValue = RLPTr(@"微调每一组声音，随时对比同一片段");
    }];
    [self addFullWidth:row toStack:self.stack height:0];
}

- (void)buildTrackAndSignalHeader {
    RLPTheme *t = [RLPTheme current];

    // 1) 顶部 Hero 卡：96–116pt 大封面 + 右侧（标题/艺术家/规格/详情/播放 + 显眼输出设备切换条）
    NSView *card = [self cardWithIdentifier:@"wb.trackcard"];
    card.layer.cornerRadius = t.rLg;
    card.layer.backgroundColor = t.card.CGColor;
    card.layer.borderColor = t.hairline.CGColor;
    [card.heightAnchor constraintGreaterThanOrEqualToConstant:124].active = YES;

    NSStackView *heroRow = [[NSStackView alloc] init];
    heroRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    heroRow.alignment = NSLayoutAttributeCenterY;
    heroRow.spacing = 16;
    heroRow.edgeInsets = NSEdgeInsetsMake(16, 18, 16, 18);
    heroRow.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:heroRow];
    [NSLayoutConstraint activateConstraints:@[
        [heroRow.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [heroRow.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [heroRow.topAnchor constraintEqualToAnchor:card.topAnchor],
        [heroRow.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    self.trackCover = [[RLPWorkbenchCoverImageView alloc] initWithFrame:NSZeroRect];
    self.trackCover.identifier = @"wb.trackcover";
    self.trackCover.translatesAutoresizingMaskIntoConstraints = NO;
    self.trackCover.wantsLayer = YES;
    self.trackCover.layer.cornerRadius = t.rMd;
    self.trackCover.layer.masksToBounds = YES;
    self.trackCover.layer.backgroundColor = t.cardAlt.CGColor;
    self.trackCover.layer.borderWidth = 1.0;
    self.trackCover.layer.borderColor = t.line.CGColor;
    self.trackCoverPlaceholderImage = [NSImage imageWithSystemSymbolName:@"music.note"
                                                  accessibilityDescription:RLPTr(@"封面")];
    self.trackCover.imageScaling = NSImageScaleProportionallyDown;
    self.trackCover.showsPlaceholder = YES;
    self.trackCover.image = self.trackCoverPlaceholderImage;
    self.trackCover.contentTintColor = t.mut;
    [self.trackCover setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.trackCover setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationVertical];
    [self.trackCover setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.trackCover setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationVertical];

    self.trackCoverPlaceholder = [[NSImageView alloc] initWithFrame:NSZeroRect];
    self.trackCoverPlaceholder.translatesAutoresizingMaskIntoConstraints = NO;
    self.trackCoverPlaceholder.imageScaling = NSImageScaleProportionallyDown;
    self.trackCoverPlaceholder.image = self.trackCoverPlaceholderImage;
    self.trackCoverPlaceholder.contentTintColor = t.mut;
    [self.trackCover addSubview:self.trackCoverPlaceholder];
    self.trackCoverWidthConstraint = [self.trackCover.widthAnchor constraintEqualToConstant:96];
    self.trackCoverHeightConstraint = [self.trackCover.heightAnchor constraintEqualToConstant:96];
    self.trackPlaceholderWidthConstraint = [self.trackCoverPlaceholder.widthAnchor constraintEqualToConstant:34];
    self.trackPlaceholderHeightConstraint = [self.trackCoverPlaceholder.heightAnchor constraintEqualToConstant:34];
    [NSLayoutConstraint activateConstraints:@[
        self.trackCoverWidthConstraint,
        self.trackCoverHeightConstraint,
        [self.trackCoverPlaceholder.centerXAnchor constraintEqualToAnchor:self.trackCover.centerXAnchor],
        [self.trackCoverPlaceholder.centerYAnchor constraintEqualToAnchor:self.trackCover.centerYAnchor],
        self.trackPlaceholderWidthConstraint,
        self.trackPlaceholderHeightConstraint,
    ]];

    NSStackView *rightCol = [[NSStackView alloc] init];
    rightCol.orientation = NSUserInterfaceLayoutOrientationVertical;
    rightCol.alignment = NSLayoutAttributeLeading;
    rightCol.spacing = 10;
    [rightCol setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [rightCol setContentHuggingPriority:100 forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView *topRow = [[NSStackView alloc] init];
    topRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    topRow.alignment = NSLayoutAttributeCenterY;
    topRow.spacing = 12;
    [topRow setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView *metaCol = [[NSStackView alloc] init];
    metaCol.orientation = NSUserInterfaceLayoutOrientationVertical;
    metaCol.alignment = NSLayoutAttributeLeading;
    metaCol.spacing = 3;
    [metaCol setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.trackTitle = RLPLabel(RLPTr(@"还没有在播放的音乐"), t.heading, t.hero);
    self.trackTitle.tag = 0;
    self.trackTitle.maximumNumberOfLines = 1;
    self.trackTitle.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.trackTitle setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.trackSub = RLPLabel(RLPTr(@"挑一张专辑开始聆听"), t.body, t.mut);
    self.trackSub.tag = 1;
    self.trackSub.maximumNumberOfLines = 1;
    self.trackSub.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.trackSub setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.heroSpecLabel = RLPLabel(@"—", t.small, t.text2);
    self.heroSpecLabel.identifier = @"wb.trackspec";
    self.heroSpecLabel.tag = 2;
    self.heroSpecLabel.maximumNumberOfLines = 1;
    self.heroSpecLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.heroSpecLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [metaCol addArrangedSubview:self.trackTitle];
    [metaCol addArrangedSubview:self.trackSub];
    [metaCol addArrangedSubview:self.heroSpecLabel];
    [self.headerLabels addObjectsFromArray:@[self.trackTitle, self.trackSub, self.heroSpecLabel]];

    NSButton *playBtn = [NSButton buttonWithTitle:RLPTr(@"播放") target:self action:@selector(onTrackCardPlay:)];
    playBtn.bezelStyle = NSBezelStyleRounded;
    playBtn.wantsLayer = YES;
    playBtn.layer.backgroundColor = t.accent.CGColor;
    playBtn.layer.cornerRadius = t.rSm;
    playBtn.contentTintColor = NSColor.whiteColor;
    playBtn.identifier = @"wb.trackplay";
    self.trackPlayBtn = playBtn;
    [playBtn.widthAnchor constraintEqualToConstant:76].active = YES;
    [playBtn setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [playBtn setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSButton *detailBtn = [NSButton buttonWithTitle:RLPTr(@"本次播放路径…") target:self action:@selector(showSignalChainDetail:)];
    detailBtn.bezelStyle = NSBezelStyleRounded;
    detailBtn.font = t.small;
    detailBtn.identifier = @"wb.chaindetail";
    [detailBtn setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [detailBtn setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSView *metaSpacer = [[NSView alloc] init];
    [metaSpacer setContentHuggingPriority:50 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [metaSpacer setContentCompressionResistancePriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView *actionsRow = [[NSStackView alloc] init];
    actionsRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    actionsRow.alignment = NSLayoutAttributeCenterY;
    actionsRow.spacing = 8;
    [actionsRow setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [actionsRow setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [actionsRow addArrangedSubview:detailBtn];
    [actionsRow addArrangedSubview:playBtn];

    [topRow addArrangedSubview:metaCol];
    [topRow addArrangedSubview:metaSpacer];
    [topRow addArrangedSubview:actionsRow];
    [rightCol addArrangedSubview:topRow];
    [topRow.widthAnchor constraintEqualToAnchor:rightCol.widthAnchor].active = YES;

    // 顶部显眼输出后端与设备切换器留在 Hero 内，与输出规格卡的 backendPopup / devicePopup / hogCheck 共享同一状态
    NSStackView *devBar = [[NSStackView alloc] init];
    devBar.orientation = NSUserInterfaceLayoutOrientationVertical;
    devBar.alignment = NSLayoutAttributeLeading;
    devBar.spacing = 6;
    devBar.wantsLayer = YES;
    devBar.layer.backgroundColor = t.cardAlt.CGColor;
    devBar.layer.borderWidth = 1;
    devBar.layer.borderColor = t.hairline.CGColor;
    devBar.layer.cornerRadius = t.rSm;
    devBar.edgeInsets = NSEdgeInsetsMake(8, 10, 8, 10);
    devBar.identifier = @"wb.top.devicebar";
    [devBar.heightAnchor constraintGreaterThanOrEqualToConstant:68].active = YES;
    self.topDeviceBar = devBar;

    NSStackView *backendRow = [[NSStackView alloc] init];
    backendRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    backendRow.alignment = NSLayoutAttributeCenterY;
    backendRow.spacing = 8;
    backendRow.identifier = @"wb.top.backendrow";

    self.topBackendLabel = RLPLabel(RLPTr(@"后端"), [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold], t.text);
    self.topBackendLabel.identifier = @"wb.top.backendlabel";
    self.topBackendLabel.tag = 0;
    [self.topBackendLabel setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.topBackendLabel setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.headerLabels addObject:self.topBackendLabel];

    self.topBackendSeg = [NSSegmentedControl segmentedControlWithLabels:@[RLPTr(@"硬件直通"), RLPTr(@"系统混音"), RLPTr(@"UPnP 投放")]
                                                           trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                 target:self
                                                                 action:@selector(onTopBackendChanged:)];
    self.topBackendSeg.identifier = @"wb.top.backend";
    self.topBackendSeg.controlSize = NSControlSizeSmall;
    self.topBackendSeg.font = [NSFont systemFontOfSize:11 weight:NSFontWeightMedium];
    self.topBackendSeg.segmentDistribution = NSSegmentDistributionFit;
    self.topBackendSeg.toolTip = RLPTr(@"输出后端");
    [self.topBackendSeg setToolTip:RLPTr(@"硬件直通（独占）") forSegment:0];
    [self.topBackendSeg setToolTip:RLPTr(@"系统混音（共享）") forSegment:1];
    [self.topBackendSeg setToolTip:RLPTr(@"UPnP 投放") forSegment:2];
    [self.topBackendSeg setContentHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.topBackendSeg setContentCompressionResistancePriority:490 forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.topHogCheck = [NSButton checkboxWithTitle:RLPTr(@"独占 Hog") target:self action:@selector(onHogChanged:)];
    self.topHogCheck.identifier = @"wb.top.hog";
    self.topHogCheck.controlSize = NSControlSizeSmall;
    self.topHogCheck.font = t.small;
    self.topHogCheck.toolTip = RLPTr(@"独占 Hog");
    if ([self.topHogCheck.cell isKindOfClass:[NSButtonCell class]]) {
        ((NSButtonCell *)self.topHogCheck.cell).lineBreakMode = NSLineBreakByTruncatingTail;
    }
    [self.topHogCheck setContentHuggingPriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.topHogCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSView *backendSpacer = [[NSView alloc] init];
    [backendSpacer setContentHuggingPriority:50 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [backendSpacer setContentCompressionResistancePriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

    [backendRow addArrangedSubview:self.topBackendLabel];
    [backendRow addArrangedSubview:self.topBackendSeg];
    [backendRow addArrangedSubview:self.topHogCheck];
    [backendRow addArrangedSubview:backendSpacer];

    self.topDeviceLabel = RLPLabel(RLPTr(@"输出设备"), [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold], t.text);
    self.topDeviceLabel.identifier = @"wb.top.devicelabel";
    self.topDeviceLabel.tag = 0;
    [self.topDeviceLabel setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.topDeviceLabel setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.headerLabels addObject:self.topDeviceLabel];

    self.topDevicePopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.topDevicePopup.identifier = @"wb.top.device";
    self.topDevicePopup.target = self;
    self.topDevicePopup.action = @selector(onDeviceChanged:);
    self.topDevicePopup.font = t.small;
    self.topDevicePopup.toolTip = RLPTr(@"输出设备");
    RLPWorkbenchMakePopupTruncate(self.topDevicePopup);
    [self.topDevicePopup setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSLayoutConstraint *topDevMinW = [self.topDevicePopup.widthAnchor constraintGreaterThanOrEqualToConstant:180];
    topDevMinW.priority = NSLayoutPriorityDefaultHigh;
    topDevMinW.active = YES;
    NSLayoutConstraint *topDevMaxW = [self.topDevicePopup.widthAnchor constraintLessThanOrEqualToConstant:480];
    topDevMaxW.priority = NSLayoutPriorityDefaultHigh;
    topDevMaxW.active = YES;
    [self.topDevicePopup.heightAnchor constraintGreaterThanOrEqualToConstant:28].active = YES;

    self.topDeviceRefreshBtn = RLPSymbolButton(@"arrow.clockwise", RLPTr(@"刷新列表"), self, @selector(onRefreshDevicesClicked:));
    self.topDeviceRefreshBtn.identifier = @"wb.top.device.refresh";
    self.topDeviceRefreshBtn.keyEquivalent = @"";
    self.topDeviceRefreshBtn.refusesFirstResponder = YES;
    self.topDeviceRefreshBtn.contentTintColor = t.text;
    [self.topDeviceRefreshBtn.widthAnchor constraintEqualToConstant:24].active = YES;
    [self.topDeviceRefreshBtn.heightAnchor constraintEqualToConstant:24].active = YES;
    [self.topDeviceRefreshBtn setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.topDeviceRefreshBtn setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSView *devSpacer = [[NSView alloc] init];
    [devSpacer setContentHuggingPriority:50 forOrientation:NSLayoutConstraintOrientationHorizontal];
    [devSpacer setContentCompressionResistancePriority:1 forOrientation:NSLayoutConstraintOrientationHorizontal];

    NSStackView *deviceRow = [[NSStackView alloc] init];
    deviceRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    deviceRow.alignment = NSLayoutAttributeCenterY;
    deviceRow.spacing = 8;
    deviceRow.identifier = @"wb.top.devicerow";

    [deviceRow addArrangedSubview:self.topDeviceLabel];
    [deviceRow addArrangedSubview:self.topDevicePopup];
    [deviceRow addArrangedSubview:self.topDeviceRefreshBtn];
    [deviceRow addArrangedSubview:devSpacer];

    [devBar addArrangedSubview:backendRow];
    [devBar addArrangedSubview:deviceRow];
    [backendRow.widthAnchor constraintEqualToAnchor:devBar.widthAnchor constant:-20].active = YES;
    [deviceRow.widthAnchor constraintEqualToAnchor:devBar.widthAnchor constant:-20].active = YES;
    [rightCol addArrangedSubview:devBar];
    [devBar.widthAnchor constraintEqualToAnchor:rightCol.widthAnchor].active = YES;
    [self populateDevicePopups];

    [heroRow addArrangedSubview:self.trackCover];
    [heroRow addArrangedSubview:rightCol];
    [self addFullWidth:card toStack:self.stack height:0];

    __weak __typeof__(self) weakDevSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakDevSelf;
        if (!s) return;
        playBtn.title = RLPTr(@"播放");
        detailBtn.title = RLPTr(@"本次播放路径…");
        s.topBackendLabel.stringValue = RLPTr(@"后端");
        [s.topBackendSeg setLabel:RLPTr(@"硬件直通") forSegment:0];
        [s.topBackendSeg setLabel:RLPTr(@"系统混音") forSegment:1];
        [s.topBackendSeg setLabel:RLPTr(@"UPnP 投放") forSegment:2];
        s.topBackendSeg.toolTip = RLPTr(@"输出后端");
        [s.topBackendSeg setToolTip:RLPTr(@"硬件直通（独占）") forSegment:0];
        [s.topBackendSeg setToolTip:RLPTr(@"系统混音（共享）") forSegment:1];
        [s.topBackendSeg setToolTip:RLPTr(@"UPnP 投放") forSegment:2];
        [s.topBackendSeg invalidateIntrinsicContentSize];
        s.topHogCheck.title = RLPTr(@"独占 Hog");
        s.topHogCheck.toolTip = RLPTr(@"独占 Hog");
        const BOOL upnp = [s isUpnpBackend];
        s.topDeviceLabel.stringValue = upnp ? RLPTr(@"目标渲染器") : RLPTr(@"输出设备");
        s.topDevicePopup.toolTip = upnp ? RLPTr(@"目标渲染器") : RLPTr(@"输出设备");
        s.topDeviceRefreshBtn.toolTip = upnp ? RLPTr(@"重新发现") : RLPTr(@"刷新列表");
    }];

    // 2) 独立信号链卡：标题 + 位准状态 + 三摘要（源/处理/输出）+ 7 节点交互链
    NSView *chainCard = [self cardWithIdentifier:@"wb.chaincard"];
    chainCard.layer.backgroundColor = t.bg2.CGColor;
    chainCard.layer.borderColor = t.line.CGColor;
    self.chainCard = chainCard;

    NSStackView *inner = [[NSStackView alloc] init];
    inner.orientation = NSUserInterfaceLayoutOrientationVertical;
    inner.alignment = NSLayoutAttributeLeading;
    inner.spacing = 10;
    inner.detachesHiddenViews = YES;
    inner.edgeInsets = NSEdgeInsetsMake(12, 16, 12, 16);
    inner.translatesAutoresizingMaskIntoConstraints = NO;
    [chainCard addSubview:inner];
    [NSLayoutConstraint activateConstraints:@[
        [inner.leadingAnchor constraintEqualToAnchor:chainCard.leadingAnchor],
        [inner.trailingAnchor constraintEqualToAnchor:chainCard.trailingAnchor],
        [inner.topAnchor constraintEqualToAnchor:chainCard.topAnchor],
        [inner.bottomAnchor constraintEqualToAnchor:chainCard.bottomAnchor],
    ]];

    NSStackView *chainHead = [[NSStackView alloc] init];
    chainHead.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    chainHead.alignment = NSLayoutAttributeCenterY;
    chainHead.spacing = 8;
    NSTextField *chainTitle = [self sectionTitle:RLPWorkbenchBiText(@"信号链", @"Signal Chain")];
    chainTitle.tag = 0;
    chainTitle.maximumNumberOfLines = 1;
    chainTitle.lineBreakMode = NSLineBreakByTruncatingTail;
    [chainTitle setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSTextField *chainHint = RLPLabel(RLPWorkbenchBiText(@"点击节点可微调当前路径", @"Click any node to adjust"), t.caption, t.mut);
    chainHint.tag = 1;
    chainHint.maximumNumberOfLines = 1;
    chainHint.lineBreakMode = NSLineBreakByTruncatingTail;
    [chainHint setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.headerLabels addObjectsFromArray:@[chainTitle, chainHint]];
    [chainHead addArrangedSubview:chainTitle];
    [chainHead addArrangedSubview:[[NSView alloc] init]];
    [chainHead addArrangedSubview:chainHint];
    [inner addArrangedSubview:chainHead];
    [chainHead.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-32].active = YES;
    [self.langUpdaters addObject:^{
        chainTitle.stringValue = RLPWorkbenchBiText(@"信号链", @"Signal Chain");
        chainHint.stringValue = RLPWorkbenchBiText(@"点击节点可微调当前路径", @"Click any node to adjust");
    }];

    self.bpLine = RLPLabel(@"", t.small, t.mut);
    self.bpLine.maximumNumberOfLines = 2;
    self.bpLine.lineBreakMode = NSLineBreakByWordWrapping;
    [self.bpLine setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [inner addArrangedSubview:self.bpLine];
    [self.bpLine.widthAnchor constraintLessThanOrEqualToAnchor:inner.widthAnchor constant:-32].active = YES;

    // 三摘要信号节点（源文件 / 声音处理 / 设备输出）
    NSStackView *sig = [[NSStackView alloc] init];
    sig.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    sig.distribution = NSStackViewDistributionFillEqually;
    sig.spacing = 10;
    sig.wantsLayer = YES;
    sig.layer.backgroundColor = t.card.CGColor;
    sig.layer.borderWidth = 1;
    sig.layer.borderColor = t.hairline.CGColor;
    sig.layer.cornerRadius = t.rSm;
    sig.edgeInsets = NSEdgeInsetsMake(8, 12, 8, 12);
    self.sigSummaryBox = sig;
    NSArray<NSString *> *caps = @[@"源文件", @"声音处理", @"设备输出"];
    NSMutableArray<NSTextField *> *vals = [NSMutableArray array];
    for (NSString *cap in caps) {
        NSString *rawCap = cap;
        NSStackView *col = [[NSStackView alloc] init];
        col.orientation = NSUserInterfaceLayoutOrientationVertical;
        col.alignment = NSLayoutAttributeLeading;
        col.spacing = 2;
        [col setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        NSTextField *lab = RLPLabel(RLPTr(rawCap), t.caption, t.mut);
        lab.tag = 1;
        lab.lineBreakMode = NSLineBreakByTruncatingTail;
        [lab setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [self.langUpdaters addObject:^{ lab.stringValue = RLPTr(rawCap); }];
        NSTextField *val = RLPLabel(@"—", t.body, t.text);
        val.tag = 0;
        val.maximumNumberOfLines = 2;
        val.lineBreakMode = NSLineBreakByTruncatingTail;
        [val setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [col addArrangedSubview:lab];
        [col addArrangedSubview:val];
        [vals addObject:val];
        [self.headerLabels addObjectsFromArray:@[lab, val]];
        [sig addArrangedSubview:col];
    }
    self.sigSrc = vals[0];
    self.sigDsp = vals[1];
    self.sigOut = vals[2];
    [inner addArrangedSubview:sig];
    [sig.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-32].active = YES;

    // 7 节点交互信号链（宽窗 7 列等分，窄窗 4+3 响应式两行，不溢出）
    self.chainContainer = [[NSStackView alloc] init];
    self.chainContainer.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.chainContainer.alignment = NSLayoutAttributeLeading;
    self.chainContainer.spacing = 6;
    self.chainContainer.detachesHiddenViews = YES;
    self.chainContainer.identifier = @"wb.chain.container";

    self.chainRow = [[NSStackView alloc] init];
    self.chainRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.chainRow.distribution = NSStackViewDistributionFillEqually;
    self.chainRow.spacing = 6;

    self.chainRow2 = [[NSStackView alloc] init];
    self.chainRow2.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.chainRow2.distribution = NSStackViewDistributionFillEqually;
    self.chainRow2.spacing = 6;
    self.chainRow2.hidden = YES;

    NSArray *nodes = @[
        @[@"src",      @"源"],
        @[@"resample", @"重采样"],
        @[@"eq",       @"EQ"],
        @[@"ir",       @"卷积 IR"],
        @[@"shaper",   @"抖动"],
        @[@"sdm",      @"SDM 调制"],
        @[@"out",      @"输出"],
    ];
    for (NSArray *n in nodes) {
        NSString *key = n[0];
        NSString *rawTitle = n[1];
        NSView *node = [self cardWithIdentifier:[NSString stringWithFormat:@"wb.node.%@", key]];
        node.layer.backgroundColor = t.card.CGColor;
        [node setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        NSTextField *title = RLPLabel(RLPTr(rawTitle), t.caption, t.mut);
        [self.langUpdaters addObject:^{ title.stringValue = RLPTr(rawTitle); }];
        title.translatesAutoresizingMaskIntoConstraints = NO;
        [title setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        NSTextField *val = RLPLabel(@"—", t.small, t.text);
        val.translatesAutoresizingMaskIntoConstraints = NO;
        val.lineBreakMode = NSLineBreakByTruncatingTail;
        [val setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        // 这行显示的是「这个节点为什么在本路径不生效」的**中性说明**
        // （例如 PCM 输出下 SDM 调制器的「PCM 输出不经过调制器」、跟随源时的
        //  「跟随源，不做重采样」）。它不是错误、也不是告警。
        // 旧实现用 t.warn（橙色告警色）⟹ 一整排正常状态被画成"哪里坏了"，
        // 离屏截图里 SDM/重采样两格都是橙字（用户观感即"页面像在报错"）。
        // 中性说明用 mut2，与 web 的 var(--mut2) 一致；真告警另有 bpLine/status 承载。
        NSTextField *why = RLPLabel(@"", [NSFont systemFontOfSize:10], t.mut2);
        why.translatesAutoresizingMaskIntoConstraints = NO;
        why.lineBreakMode = NSLineBreakByTruncatingTail;
        [why setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        why.identifier = [NSString stringWithFormat:@"wb.why.%@", key];
        NSButton *hit = [NSButton buttonWithTitle:@"" target:self action:@selector(onChainNodeClicked:)];
        hit.bordered = NO;
        hit.identifier = key;
        hit.translatesAutoresizingMaskIntoConstraints = NO;
        for (NSView *v in @[title, val, why, hit]) [node addSubview:v];
        [NSLayoutConstraint activateConstraints:@[
            [node.heightAnchor constraintEqualToConstant:60],
            [title.leadingAnchor constraintEqualToAnchor:node.leadingAnchor constant:8],
            [title.trailingAnchor constraintLessThanOrEqualToAnchor:node.trailingAnchor constant:-6],
            [title.topAnchor constraintEqualToAnchor:node.topAnchor constant:6],
            [val.leadingAnchor constraintEqualToAnchor:node.leadingAnchor constant:8],
            [val.trailingAnchor constraintEqualToAnchor:node.trailingAnchor constant:-6],
            [val.topAnchor constraintEqualToAnchor:title.bottomAnchor constant:2],
            [why.leadingAnchor constraintEqualToAnchor:node.leadingAnchor constant:8],
            [why.trailingAnchor constraintEqualToAnchor:node.trailingAnchor constant:-6],
            [why.topAnchor constraintEqualToAnchor:val.bottomAnchor constant:2],
            [hit.leadingAnchor constraintEqualToAnchor:node.leadingAnchor],
            [hit.trailingAnchor constraintEqualToAnchor:node.trailingAnchor],
            [hit.topAnchor constraintEqualToAnchor:node.topAnchor],
            [hit.bottomAnchor constraintEqualToAnchor:node.bottomAnchor],
        ]];
        self.chainNodes[key] = node;
        self.chainValues[key] = val;
        self.chainHits[key] = hit;
        [self.chainNodeList addObject:node];
        NSString *why0 = RLPChainNodeDisabledReason(key, @{});
        if (why0.length) {
            hit.enabled = NO;
            hit.toolTip = why0;
            node.alphaValue = 0.55;
        }
        [self.chainRow addArrangedSubview:node];
    }
    [self.chainContainer addArrangedSubview:self.chainRow];
    [self.chainContainer addArrangedSubview:self.chainRow2];
    [self.chainRow.widthAnchor constraintEqualToAnchor:self.chainContainer.widthAnchor].active = YES;
    [self.chainRow2.widthAnchor constraintEqualToAnchor:self.chainContainer.widthAnchor].active = YES;
    [inner addArrangedSubview:self.chainContainer];
    [self.chainContainer.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-32].active = YES;

    self.pipelineStageLine = RLPLabel(@"", [NSFont systemFontOfSize:10], t.mut);
    self.pipelineStageLine.identifier = @"wb.pipelinestage";
    self.pipelineStageLine.maximumNumberOfLines = 2;
    self.pipelineStageLine.lineBreakMode = NSLineBreakByWordWrapping;
    self.pipelineStageLine.hidden = YES;
    [self.pipelineStageLine setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [inner addArrangedSubview:self.pipelineStageLine];
    [self.pipelineStageLine.widthAnchor constraintLessThanOrEqualToAnchor:inner.widthAnchor constant:-32].active = YES;

    [self addFullWidth:chainCard toStack:self.stack height:0];
}

- (void)onTrackCardPlay:(id)sender {
    (void)sender;
    RLPPostJSON(@"/api/pause?on=0", nil);
}

- (nullable NSImage *)validTrackCoverImageFromData:(nullable NSData *)data {
    if (![data isKindOfClass:[NSData class]] || data.length == 0) return nil;
    NSImage *img = [[NSImage alloc] initWithData:data];
    if (!img || img.representations.count == 0) return nil;
    const NSSize sz = img.size;
    if (!(sz.width > 0.0 && sz.height > 0.0)) return nil;
    return img;
}

- (void)showTrackCoverPlaceholder {
    if (!self.trackCover) return;
    RLPTheme *t = [RLPTheme current];
    if (!self.trackCoverPlaceholderImage) {
        self.trackCoverPlaceholderImage = [NSImage imageWithSystemSymbolName:@"music.note"
                                                      accessibilityDescription:RLPTr(@"封面")];
    }
    self.trackCover.showsPlaceholder = YES;
    self.trackCover.imageScaling = NSImageScaleProportionallyDown;
    self.trackCover.image = self.trackCoverPlaceholderImage;
    self.trackCover.contentTintColor = t.mut;
    self.trackCover.layer.backgroundColor = t.cardAlt.CGColor;
    self.trackCover.layer.borderColor = t.line.CGColor;
    if (self.trackCoverPlaceholder) {
        self.trackCoverPlaceholder.image = self.trackCoverPlaceholderImage;
        self.trackCoverPlaceholder.contentTintColor = t.mut;
        self.trackCoverPlaceholder.hidden = NO;
    }
}

- (void)applyTrackCoverImage:(NSImage *)img {
    if (!self.trackCover || !img) {
        [self showTrackCoverPlaceholder];
        return;
    }
    self.trackCover.showsPlaceholder = NO;
    self.trackCover.imageScaling = NSImageScaleProportionallyUpOrDown;
    if (self.trackCoverPlaceholder) self.trackCoverPlaceholder.hidden = YES;
    self.trackCover.image = img;
}

- (void)loadTrackCoverFallbackWithAlbumKey:(NSString *)albumKey
                                   coverId:(NSString *)coverId
                                  coverKey:(NSString *)coverKey
                                       seq:(NSUInteger)seq {
    __weak __typeof__(self) weakSelf = self;
    if (coverId.length) {
        [[RLPCoverLoader shared] coverForSourceId:coverId completion:^(NSImage * _Nullable srcImg) {
            __typeof__(self) self_ = weakSelf;
            if (!self_ || self_.viewDisappeared || seq != self_.trackCoverSeq ||
                ![coverKey isEqualToString:(self_.trackCoverKey ?: @"")]) return;
            self_.trackCoverInFlight = NO;
            if (srcImg && srcImg.size.width > 0.0 && srcImg.size.height > 0.0) {
                [self_ applyTrackCoverImage:srcImg];
            } else {
                [self_ showTrackCoverPlaceholder];
            }
        }];
        return;
    }
    if (albumKey.length) {
        [[RLPCoverLoader shared] coverForAlbumKey:albumKey completion:^(NSImage * _Nullable albImg) {
            __typeof__(self) self_ = weakSelf;
            if (!self_ || self_.viewDisappeared || seq != self_.trackCoverSeq ||
                ![coverKey isEqualToString:(self_.trackCoverKey ?: @"")]) return;
            self_.trackCoverInFlight = NO;
            if (albImg && albImg.size.width > 0.0 && albImg.size.height > 0.0) {
                [self_ applyTrackCoverImage:albImg];
            } else {
                [self_ showTrackCoverPlaceholder];
            }
        }];
        return;
    }
    self.trackCoverInFlight = NO;
    [self showTrackCoverPlaceholder];
}

- (void)updateTrackCoverFromStatus:(NSDictionary *)st {
    if (!self.trackCover) return;
    NSString *path = RLPWorkbenchStatusPath(st);
    NSString *albumKey = RLPWorkbenchStatusString(st, @[@"albumKey", @"album_key", @"albumK"]);
    NSString *coverId = RLPWorkbenchStatusString(st, @[@"coverId", @"cover_id"]);
    NSString *coverKey = (path.length || albumKey.length || coverId.length)
        ? [NSString stringWithFormat:@"%@\n%@\n%@", path, albumKey, coverId]
        : @"";
    if (!coverKey.length || ![RLPCoreClient shared].started) {
        ++self.trackCoverSeq;
        self.trackCoverInFlight = NO;
        self.trackCoverKey = @"";
        [self showTrackCoverPlaceholder];
        return;
    }
    if ([coverKey isEqualToString:(self.trackCoverKey ?: @"")]) return;

    self.trackCoverKey = coverKey;
    const NSUInteger seq = ++self.trackCoverSeq;
    self.trackCoverInFlight = YES;
    [self showTrackCoverPlaceholder]; // 切歌/换曲先清旧图，避免短暂或失败时残留上一首封面

    if (path.length) {
        NSString *url = [NSString stringWithFormat:@"/api/cover?file=%@", RLPEnc(path)];
        __weak __typeof__(self) weakSelf = self;
        [[RLPCoreClient shared] getData:url completion:^(NSData * _Nullable data) {
            __typeof__(self) self_ = weakSelf;
            if (!self_ || self_.viewDisappeared || seq != self_.trackCoverSeq ||
                ![coverKey isEqualToString:(self_.trackCoverKey ?: @"")]) return;
            NSImage *img = [self_ validTrackCoverImageFromData:data];
            if (img) {
                self_.trackCoverInFlight = NO;
                [self_ applyTrackCoverImage:img];
                return;
            }
            [self_ loadTrackCoverFallbackWithAlbumKey:albumKey
                                              coverId:coverId
                                             coverKey:coverKey
                                                  seq:seq];
        }];
        return;
    }

    [self loadTrackCoverFallbackWithAlbumKey:albumKey
                                      coverId:coverId
                                     coverKey:coverKey
                                          seq:seq];
}

- (void)refreshTrackCard {
    NSDictionary *st = self.status ?: @{};
    NSString *path = RLPWorkbenchStatusPath(st);
    NSString *title = ([st[@"title"] isKindOfClass:[NSString class]] && ((NSString *)st[@"title"]).length)
        ? st[@"title"]
        : ([st[@"trackTitle"] isKindOfClass:[NSString class]] ? st[@"trackTitle"] : nil);
    NSString *artist = [st[@"artist"] isKindOfClass:[NSString class]] ? st[@"artist"] : nil;
    NSString *album = [st[@"album"] isKindOfClass:[NSString class]] ? st[@"album"] : nil;
    if (title.length) self.trackTitle.stringValue = title;
    else if (path.length) self.trackTitle.stringValue = path.lastPathComponent.stringByDeletingPathExtension;
    else self.trackTitle.stringValue = RLPTr(@"还没有在播放的音乐");
    NSMutableArray<NSString *> *sub = [NSMutableArray array];
    if (artist.length) [sub addObject:artist];
    if (album.length) [sub addObject:album];
    self.trackSub.stringValue = sub.count ? [sub componentsJoinedByString:@" · "] : RLPTr(@"挑一张专辑开始聆听");

    double fs = [st[@"inRate"] respondsToSelector:@selector(doubleValue)] ? [st[@"inRate"] doubleValue] : 0.0;
    if (fs <= 0 && [st[@"fs"] respondsToSelector:@selector(doubleValue)]) fs = [st[@"fs"] doubleValue];
    const NSInteger bits = [st[@"outBits"] respondsToSelector:@selector(integerValue)] ? [st[@"outBits"] integerValue]
                         : ([st[@"bits"] respondsToSelector:@selector(integerValue)] ? [st[@"bits"] integerValue] : 0);
    self.sigSrc.stringValue = (fs > 0)
        ? [NSString stringWithFormat:@"%.1f kHz%@", fs / 1000.0, bits > 0 ? [NSString stringWithFormat:@" / %ld bit", (long)bits] : @""]
        : @"—";
    NSString *bp = [st[@"bitPerfect"] isKindOfClass:[NSString class]] ? st[@"bitPerfect"] : nil;
    NSString *activeF = RLPWorkbenchActivePlaybackFilter(self.settings, st, RLPTr(@"默认"));
    self.sigDsp.stringValue = bp.length
        ? [NSString stringWithFormat:@"%@ · bit-perfect: %@", activeF, bp]
        : activeF;
    NSString *backend = [self currentEffectiveBackend];
    NSString *dev = nil;
    if ([backend isEqualToString:@"upnp"]) {
        dev = self.topDevicePopup.titleOfSelectedItem.length
            ? self.topDevicePopup.titleOfSelectedItem
            : self.upnpDevicePopup.titleOfSelectedItem;
        if (!dev.length) {
            NSString *saved = [self str:@"upnpdev" def:@""];
            dev = saved.length ? saved : RLPTr(@"未选择网络播放器");
        }
    } else {
        dev = self.topDevicePopup.titleOfSelectedItem.length
            ? self.topDevicePopup.titleOfSelectedItem
            : self.devicePopup.titleOfSelectedItem;
    }
    self.sigOut.stringValue = [NSString stringWithFormat:@"%@ · %@", dev.length ? dev : RLPTr(@"默认设备"), backend];
    if (self.heroSpecLabel) {
        NSString *specSrc = (fs > 0) ? self.sigSrc.stringValue : RLPTr(@"等待播放");
        self.heroSpecLabel.stringValue = [NSString stringWithFormat:@"%@ · %@", specSrc, self.sigDsp.stringValue];
        self.heroSpecLabel.toolTip = self.heroSpecLabel.stringValue;
    }
    [self updateTrackCoverFromStatus:st];
    self.sigOut.toolTip = self.sigOut.stringValue;
}

#pragma mark - 三页签导航

- (void)buildTabBar {
    RLPTheme *t = [RLPTheme current];
    NSStackView *bar = [[NSStackView alloc] init];
    bar.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    bar.alignment = NSLayoutAttributeCenterY;
    bar.spacing = 8;
    bar.identifier = @"wb.tabs";
    bar.translatesAutoresizingMaskIntoConstraints = NO;

    auto MakeTab = ^NSButton *(NSString *title, NSString *ident, SEL act) {
        NSButton *b = [NSButton buttonWithTitle:title target:self action:act];
        b.bezelStyle = NSBezelStyleRounded;
        b.identifier = ident;
        b.font = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
        b.wantsLayer = YES;
        b.layer.cornerRadius = t.rSm;
        b.keyEquivalent = @"";
        b.refusesFirstResponder = YES;
        return b;
    };
    self.tabBtnAB = MakeTab(RLPTr(@"播放台"), @"wb.tab.ab", @selector(onTabClicked:));
    self.tabBtnEQ = MakeTab(RLPTr(@"EQ 调音台"), @"wb.tab.eq", @selector(onTabClicked:));
    self.tabBtnMonitor = MakeTab(RLPTr(@"音质监控"), @"wb.tab.monitor", @selector(onTabClicked:));
    [bar addArrangedSubview:self.tabBtnAB];
    [bar addArrangedSubview:self.tabBtnEQ];
    [bar addArrangedSubview:self.tabBtnMonitor];
    [bar addArrangedSubview:[[NSView alloc] init]];
    [self addFullWidth:bar toStack:self.stack height:32];
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        s.tabBtnAB.title = RLPTr(@"播放台");
        s.tabBtnEQ.title = RLPTr(@"EQ 调音台");
        s.tabBtnMonitor.title = RLPTr(@"音质监控");
    }];
}

- (void)onTabClicked:(NSButton *)sender {
    if (sender == self.tabBtnAB) [self selectStudioTab:@"ab"];
    else if (sender == self.tabBtnEQ) [self selectStudioTab:@"eq"];
    else if (sender == self.tabBtnMonitor) [self selectStudioTab:@"monitor"];
}

- (void)selectStudioTab:(NSString *)tab {
    if (![@[@"ab", @"eq", @"monitor"] containsObject:tab]) return;
    self.activeTab = tab;
    self.panelAB.hidden = ![tab isEqualToString:@"ab"];
    self.panelEQ.hidden = ![tab isEqualToString:@"eq"];
    self.panelMonitor.hidden = ![tab isEqualToString:@"monitor"];
    RLPTheme *t = [RLPTheme current];
    NSArray<NSButton *> *btns = @[self.tabBtnAB, self.tabBtnEQ, self.tabBtnMonitor];
    NSArray<NSString *> *keys = @[@"ab", @"eq", @"monitor"];
    for (NSUInteger i = 0; i < btns.count; ++i) {
        const BOOL on = [keys[i] isEqualToString:tab];
        btns[i].contentTintColor = on ? t.accentText : t.mut;
        btns[i].layer.backgroundColor = (on ? t.accentWeak : NSColor.clearColor).CGColor;
    }
    if ([tab isEqualToString:@"eq"]) [self updateEqHeight];
    if ([tab isEqualToString:@"monitor"]) [self refreshMonitor];
}

- (void)buildPanels {
    self.panelAB = [[NSStackView alloc] init];
    self.panelAB.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.panelAB.alignment = NSLayoutAttributeLeading;
    self.panelAB.spacing = 12;
    self.panelAB.detachesHiddenViews = YES;
    self.panelAB.identifier = @"wb.panel.ab";
    self.panelAB.translatesAutoresizingMaskIntoConstraints = NO;
    [self addFullWidth:self.panelAB toStack:self.stack height:0];

    self.panelEQ = [[NSStackView alloc] init];
    self.panelEQ.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.panelEQ.alignment = NSLayoutAttributeLeading;
    self.panelEQ.spacing = 12;
    self.panelEQ.detachesHiddenViews = YES;
    self.panelEQ.identifier = @"wb.panel.eq";
    self.panelEQ.hidden = YES;
    self.panelEQ.translatesAutoresizingMaskIntoConstraints = NO;
    [self addFullWidth:self.panelEQ toStack:self.stack height:0];

    self.panelMonitor = [[NSStackView alloc] init];
    self.panelMonitor.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.panelMonitor.alignment = NSLayoutAttributeLeading;
    self.panelMonitor.spacing = 12;
    self.panelMonitor.detachesHiddenViews = YES;
    self.panelMonitor.identifier = @"wb.panel.monitor";
    self.panelMonitor.hidden = YES;
    self.panelMonitor.translatesAutoresizingMaskIntoConstraints = NO;
    [self addFullWidth:self.panelMonitor toStack:self.stack height:0];

    // Tab 1: 播放台
    [self buildABSlots];
    [self buildProfiles];
    [self buildStudioRack];
    [self buildQuickEqBar];

    // Tab 2: EQ 调音台
    [self buildEqSection];

    // Tab 3: 音质监控
    [self buildMonitorSection];
}

#pragma mark - 播放台：A-D 固定工具区

static NSString *RLPABNormValue(id _Nullable v) {
    if ([v isKindOfClass:[NSString class]]) return (NSString *)v;
    if ([v isKindOfClass:[NSNumber class]]) return [(NSNumber *)v stringValue];
    return @"";
}

static BOOL RLPABParseDoubleStrict(NSString *s, double *outVal) {
    if (!s.length) return NO;
    NSScanner *sc = [NSScanner scannerWithString:s];
    double val = 0.0;
    if (![sc scanDouble:&val] || !sc.isAtEnd) return NO;
    if (outVal) *outVal = val;
    return YES;
}

static BOOL RLPABValueEqual(NSString *a, NSString *b) {
    if ([a isEqualToString:b]) return YES;
    const BOOL aEmptyOrZero = (a.length == 0 || [a isEqualToString:@"0"]);
    const BOOL bEmptyOrZero = (b.length == 0 || [b isEqualToString:@"0"]);
    if (aEmptyOrZero && bEmptyOrZero) return YES;
    double da = 0.0, db = 0.0;
    if (RLPABParseDoubleStrict(a, &da) && RLPABParseDoubleStrict(b, &db)) {
        const double diff = da - db;
        return (diff > -1e-9 && diff < 1e-9);
    }
    return NO;
}

static BOOL RLPABSlotMatchesSettings(NSDictionary * _Nullable slot, NSDictionary * _Nullable settings) {
    if (![slot isKindOfClass:[NSDictionary class]] || !slot.count) return NO;
    if (![settings isKindOfClass:[NSDictionary class]] || !settings.count) return NO;
    for (NSString *k in slot) {
        NSString *sv = RLPABNormValue(slot[k]);
        id rawCv = settings[k];
        if (!rawCv) {
            if (sv.length > 0 && ![sv isEqualToString:@"0"]) return NO;
            continue;
        }
        NSString *cv = RLPABNormValue(rawCv);
        if (!RLPABValueEqual(sv, cv)) return NO;
    }
    return YES;
}

- (void)buildABSlots {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.ab"];
    NSStackView *inner = [[NSStackView alloc] init];
    inner.orientation = NSUserInterfaceLayoutOrientationVertical;
    inner.alignment = NSLayoutAttributeLeading;
    inner.spacing = 8;
    inner.edgeInsets = NSEdgeInsetsMake(12, 14, 12, 14);
    inner.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:inner];
    [NSLayoutConstraint activateConstraints:@[
        [inner.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [inner.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [inner.topAnchor constraintEqualToAnchor:card.topAnchor],
        [inner.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSTextField *ti = [self sectionTitle:RLPTr(@"A/B 对比 · 四组独立调音")];
    ti.lineBreakMode = NSLineBreakByTruncatingTail;
    [ti setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [inner addArrangedSubview:ti];
    [ti.widthAnchor constraintLessThanOrEqualToAnchor:inner.widthAnchor constant:-28].active = YES;

    NSTextField *note = RLPLabel(RLPTr(@"只切滤波/升频/DSD/EQ 等听感键，不含音量、设备、后端与独占。成功回读后才高亮当前组。"), t.small, t.mut);
    note.maximumNumberOfLines = 0;
    note.lineBreakMode = NSLineBreakByWordWrapping;
    [note setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [inner addArrangedSubview:note];
    [note.widthAnchor constraintLessThanOrEqualToAnchor:inner.widthAnchor constant:-28].active = YES;
    [self.langUpdaters addObject:^{
        ti.stringValue = RLPTr(@"A/B 对比 · 四组独立调音");
        note.stringValue = RLPTr(@"只切滤波/升频/DSD/EQ 等听感键，不含音量、设备、后端与独占。成功回读后才高亮当前组。");
    }];

    self.abGridStack = [[NSStackView alloc] init];
    self.abGridStack.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.abGridStack.alignment = NSLayoutAttributeLeading;
    self.abGridStack.spacing = 8;
    self.abGridStack.detachesHiddenViews = YES;
    [self.abGridStack setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.abRow1 = [[NSStackView alloc] init];
    self.abRow1.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.abRow1.distribution = NSStackViewDistributionFillEqually;
    self.abRow1.spacing = 8;

    self.abRow2 = [[NSStackView alloc] init];
    self.abRow2.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.abRow2.distribution = NSStackViewDistributionFillEqually;
    self.abRow2.spacing = 8;
    self.abRow2.hidden = YES;

    self.abSlotCards = [NSMutableArray array];
    NSArray *names = @[@"A", @"B", @"C", @"D"];
    for (NSInteger i = 0; i < kABSlotCount; ++i) {
        NSView *slot = [[NSView alloc] initWithFrame:NSZeroRect];
        slot.wantsLayer = YES;
        slot.layer.cornerRadius = t.rSm;
        slot.layer.backgroundColor = t.card.CGColor;
        slot.layer.borderWidth = 1;
        slot.layer.borderColor = t.hairline.CGColor;
        slot.identifier = [NSString stringWithFormat:@"wb.abslot.%ld", (long)i];
        [slot setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

        NSTextField *big = RLPLabel(names[i], t.heading, t.hero);
        big.translatesAutoresizingMaskIntoConstraints = NO;
        big.tag = 0;
        NSButton *pick = [NSButton buttonWithTitle:RLPTr(@"切换") target:self action:@selector(onABPick:)];
        pick.bezelStyle = NSBezelStyleRounded;
        pick.controlSize = NSControlSizeSmall;
        pick.identifier = [NSString stringWithFormat:@"wb.ab.%ld", (long)i];
        pick.tag = i;
        pick.font = t.small;
        pick.translatesAutoresizingMaskIntoConstraints = NO;
        [pick setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        NSButton *save = [NSButton buttonWithTitle:RLPTr(@"存为") target:self action:@selector(onABSave:)];
        save.bezelStyle = NSBezelStyleRounded;
        save.controlSize = NSControlSizeSmall;
        save.tag = i;
        save.font = t.small;
        save.translatesAutoresizingMaskIntoConstraints = NO;
        [save setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [self.langUpdaters addObject:^{
            pick.title = RLPTr(@"切换");
            save.title = RLPTr(@"存为");
        }];
        NSStackView *btnRow = [[NSStackView alloc] init];
        btnRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        btnRow.alignment = NSLayoutAttributeCenterY;
        btnRow.spacing = 6;
        btnRow.translatesAutoresizingMaskIntoConstraints = NO;
        [btnRow setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [btnRow addArrangedSubview:pick];
        [btnRow addArrangedSubview:save];

        NSTextField *sum = RLPLabel(RLPTr(@"未保存"), t.caption, t.mut);
        sum.translatesAutoresizingMaskIntoConstraints = NO;
        sum.lineBreakMode = NSLineBreakByTruncatingTail;
        sum.identifier = [NSString stringWithFormat:@"wb.absum.%ld", (long)i];
        [sum setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [self.headerLabels addObject:big];
        for (NSView *v in @[big, btnRow, sum]) [slot addSubview:v];
        [NSLayoutConstraint activateConstraints:@[
            [slot.heightAnchor constraintEqualToConstant:94],
            [big.leadingAnchor constraintEqualToAnchor:slot.leadingAnchor constant:10],
            [big.topAnchor constraintEqualToAnchor:slot.topAnchor constant:8],
            [btnRow.leadingAnchor constraintEqualToAnchor:slot.leadingAnchor constant:10],
            [btnRow.trailingAnchor constraintLessThanOrEqualToAnchor:slot.trailingAnchor constant:-8],
            [btnRow.topAnchor constraintEqualToAnchor:big.bottomAnchor constant:6],
            [sum.leadingAnchor constraintEqualToAnchor:slot.leadingAnchor constant:10],
            [sum.trailingAnchor constraintEqualToAnchor:slot.trailingAnchor constant:-8],
            [sum.topAnchor constraintEqualToAnchor:btnRow.bottomAnchor constant:6],
        ]];
        [self.abButtons addObject:pick];
        [self.abSummaries addObject:sum];
        [self.abSlotCards addObject:slot];
        [self.abRow1 addArrangedSubview:slot];
    }
    [self.abGridStack addArrangedSubview:self.abRow1];
    [self.abGridStack addArrangedSubview:self.abRow2];
    [self.abRow1.widthAnchor constraintEqualToAnchor:self.abGridStack.widthAnchor].active = YES;
    [self.abRow2.widthAnchor constraintEqualToAnchor:self.abGridStack.widthAnchor].active = YES;
    [inner addArrangedSubview:self.abGridStack];
    [self.abGridStack.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;
    [self addFullWidth:card toStack:self.panelAB height:0];
}

- (void)persistABSlots {
    [[NSUserDefaults standardUserDefaults] setObject:self.abSlots forKey:kABSlotsKey];
}

- (void)onABSave:(NSButton *)sender {
    const NSInteger idx = sender ? sender.tag : -1;
    if (idx < 0 || idx >= (NSInteger)self.abSlots.count) return;
    NSDictionary *snap = RLPABSnapshotFromSettings(self.settings);
    if (!snap.count) { RLPToast(RLPTr(@"设置还没读到")); return; }
    self.abSlots[(NSUInteger)idx] = snap;
    self.abPickedSlot = idx;
    ++self.abPickSeq;
    [self persistABSlots];
    [self refreshAB];
    RLPToast([NSString stringWithFormat:@"%@ %@", RLPTr(@"已存为"), @[@"A",@"B",@"C",@"D"][idx]]);
}

- (void)onABPick:(NSButton *)sender {
    const NSInteger idx = sender ? sender.tag : -1;
    if (idx < 0 || idx >= (NSInteger)self.abSlots.count) return;
    NSDictionary *snap = self.abSlots[(NSUInteger)idx];
    if (![snap isKindOfClass:[NSDictionary class]] || !snap.count) {
        RLPToast(RLPTr(@"这个槽还没保存 · 点「存为」把当前设置存进来"));
        return;
    }
    NSString *body = RLPABFormBody(snap);
    if (!body.length) return;
    self.statusMessage.stringValue = RLPTr(@"应用中…");
    // 通过 postSettings: 走统一事务路径（失败不假装高亮）
    self.abPendingPickSlot = idx;
    self.inABPickPost = YES;
    ++self.abPickSeq;
    [self postSettings:snap];
    self.inABPickPost = NO;
    self.abPendingPickSlot = -1;
}

- (NSInteger)resolveActiveABSlot {
    if (self.abPickedSlot >= 0 && self.abPickedSlot < (NSInteger)self.abSlots.count) {
        NSDictionary *picked = self.abSlots[(NSUInteger)self.abPickedSlot];
        if (RLPABSlotMatchesSettings(picked, self.settings)) {
            return self.abPickedSlot;
        }
        self.abPickedSlot = -1;
    }
    return RLPABMatchSlot(self.settings, self.abSlots);
}

- (void)refreshAB {
    RLPTheme *t = [RLPTheme current];
    const NSInteger hit = [self resolveActiveABSlot];
    self.abActive = hit;
    NSColor *activeBorder = t.isClassic
        ? (t.danger ?: [NSColor colorWithSRGBRed:0.92 green:0.20 blue:0.24 alpha:1.0])
        : t.accent;
    for (NSInteger i = 0; i < (NSInteger)self.abButtons.count; ++i) {
        NSButton *b = self.abButtons[i];
        const BOOL on = (i == hit);
        b.font = [NSFont systemFontOfSize:12 weight:on ? NSFontWeightBold : NSFontWeightRegular];
        b.contentTintColor = on ? t.accentText : t.text;
        NSDictionary *s = self.abSlots[i];
        self.abSummaries[i].stringValue = RLPABSlotSummary(s);
        self.abSummaries[i].toolTip = RLPABSlotSummary(s);
        self.abSummaries[i].textColor = on ? t.accentText : t.mut;
        NSView *slot = (i < (NSInteger)self.abSlotCards.count) ? self.abSlotCards[(NSUInteger)i] : b.superview;
        if (slot) {
            slot.wantsLayer = YES;
            slot.layer.cornerRadius = t.rSm;
            slot.layer.backgroundColor = t.card.CGColor;
            slot.layer.borderWidth = on ? 2.0 : 1.0;
            slot.layer.borderColor = (on ? activeBorder : t.hairline).CGColor;
        }
    }
}

#pragma mark - 播放台：/api/profiles 命名配置档（入口收拢 + 同层折叠面板，无内嵌滚动条）

- (void)buildProfiles {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.profiles"];
    NSStackView *inner = [[NSStackView alloc] init];
    inner.orientation = NSUserInterfaceLayoutOrientationVertical;
    inner.alignment = NSLayoutAttributeLeading;
    inner.spacing = 8;
    inner.detachesHiddenViews = YES;
    inner.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
    inner.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:inner];
    [NSLayoutConstraint activateConstraints:@[
        [inner.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [inner.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [inner.topAnchor constraintEqualToAnchor:card.topAnchor],
        [inner.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSTextField *ti = [self sectionTitle:RLPTr(@"配置档")];
    self.profileStatus = RLPLabel(RLPTr(@"还没有配置档"), t.caption, t.mut);
    self.profileStatus.identifier = @"wb.profile.status";
    self.profileStatus.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.profileStatus setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.profileToggleButton = [NSButton buttonWithTitle:RLPTr(@"展开 ▸") target:self action:@selector(onProfileToggle:)];
    self.profileToggleButton.bezelStyle = NSBezelStyleRounded;
    self.profileToggleButton.identifier = @"wb.profile.toggle";
    self.profileToggleButton.font = t.small;

    NSStackView *entryRow = [[NSStackView alloc] init];
    entryRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    entryRow.alignment = NSLayoutAttributeCenterY;
    entryRow.spacing = 8;
    [entryRow addArrangedSubview:ti];
    [entryRow addArrangedSubview:self.profileStatus];
    [entryRow addArrangedSubview:[[NSView alloc] init]];
    [entryRow addArrangedSubview:self.profileToggleButton];
    [inner addArrangedSubview:entryRow];
    [entryRow.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;

    self.profilePanelBox = [[NSStackView alloc] init];
    self.profilePanelBox.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.profilePanelBox.alignment = NSLayoutAttributeLeading;
    self.profilePanelBox.spacing = 8;
    self.profilePanelBox.detachesHiddenViews = YES;
    self.profilePanelBox.identifier = @"wb.profile.panel";
    self.profilePanelBox.hidden = YES;

    self.profileTable = [[NSTableView alloc] initWithFrame:NSMakeRect(0, 0, 640, 28)];
    self.profileTable.identifier = @"wb.profile.list";
    self.profileTable.headerView = nil;
    self.profileTable.rowHeight = 24;
    self.profileTable.backgroundColor = NSColor.clearColor;
    self.profileTable.selectionHighlightStyle = NSTableViewSelectionHighlightStyleRegular;
    self.profileTable.dataSource = self;
    self.profileTable.delegate = self;
    self.profileTable.autoresizingMask = NSViewWidthSizable;
    if (@available(macOS 11.0, *)) self.profileTable.style = NSTableViewStylePlain;
    NSTableColumn *col = [[NSTableColumn alloc] initWithIdentifier:@"profile"];
    col.resizingMask = NSTableColumnAutoresizingMask;
    [self.profileTable addTableColumn:col];
    self.profileTable.columnAutoresizingStyle = NSTableViewUniformColumnAutoresizingStyle;

    // 关键：关闭内嵌滚动条并按行数撑开高度，确保页面只有外层一根滚动条
    self.profileScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    self.profileScroll.translatesAutoresizingMaskIntoConstraints = NO;
    self.profileScroll.hasVerticalScroller = NO;
    self.profileScroll.hasHorizontalScroller = NO;
    self.profileScroll.drawsBackground = NO;
    self.profileScroll.borderType = NSNoBorder;
    self.profileScroll.documentView = self.profileTable;
    self.profileScrollHeight = [self.profileScroll.heightAnchor constraintEqualToConstant:28];
    self.profileScrollHeight.active = YES;

    self.profileSaveButton = [NSButton buttonWithTitle:RLPTr(@"保存当前为配置档…") target:self action:@selector(onProfileSave:)];
    self.profileSaveButton.bezelStyle = NSBezelStyleRounded;
    self.profileSaveButton.identifier = @"wb.profile.save";
    self.profileSaveButton.font = t.small;

    self.profileApplyButton = [NSButton buttonWithTitle:RLPTr(@"应用") target:self action:@selector(onProfileApply:)];
    self.profileApplyButton.bezelStyle = NSBezelStyleRounded;
    self.profileApplyButton.identifier = @"wb.profile.apply";
    self.profileApplyButton.font = t.small;

    self.profileDeleteButton = [NSButton buttonWithTitle:RLPTr(@"删除") target:self action:@selector(onProfileDelete:)];
    self.profileDeleteButton.bezelStyle = NSBezelStyleRounded;
    self.profileDeleteButton.identifier = @"wb.profile.delete";
    self.profileDeleteButton.font = t.small;

    NSStackView *btnRow = [[NSStackView alloc] init];
    btnRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    btnRow.spacing = 8;
    for (NSView *v in @[self.profileSaveButton, self.profileApplyButton, self.profileDeleteButton])
        [btnRow addArrangedSubview:v];

    [self.profilePanelBox addArrangedSubview:self.profileScroll];
    [self.profilePanelBox addArrangedSubview:btnRow];
    [inner addArrangedSubview:self.profilePanelBox];
    [self.profilePanelBox.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;
    [self.profileScroll.widthAnchor constraintEqualToAnchor:self.profilePanelBox.widthAnchor].active = YES;
    [self addFullWidth:card toStack:self.panelAB height:0];
    [self refreshProfileStatus];
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"配置档");
        s.profileToggleButton.title = s.profilePanelExpanded ? RLPTr(@"收起 ▾") : RLPTr(@"展开 ▸");
        s.profileSaveButton.title = RLPTr(@"保存当前为配置档…");
        s.profileApplyButton.title = RLPTr(@"应用");
        s.profileDeleteButton.title = RLPTr(@"删除");
    }];
}

- (void)onProfileToggle:(id)sender {
    (void)sender;
    self.profilePanelExpanded = !self.profilePanelExpanded;
    self.profilePanelBox.hidden = !self.profilePanelExpanded;
    self.profileToggleButton.title = self.profilePanelExpanded ? RLPTr(@"收起 ▾") : RLPTr(@"展开 ▸");
}

- (void)refreshProfileStatus {
    const CGFloat h = MAX(28.0, (CGFloat)self.profiles.count * 24.0 + 4.0);
    self.profileScrollHeight.constant = h;
    self.profileStatus.textColor = [RLPTheme current].mut;
    if (self.profiles.count == 0) {
        self.profileStatus.stringValue = RLPTr(@"还没有配置档");
    } else {
        NSString *count = [NSString stringWithFormat:RLPTr(@"共 %ld 档"), (long)self.profiles.count];
        NSString *activeName = nil;
        for (NSDictionary *p in self.profiles) {
            id pid = p[@"id"];
            if ([pid isKindOfClass:[NSString class]] && [(NSString *)pid isEqualToString:self.profileActive]) {
                activeName = [p[@"name"] isKindOfClass:[NSString class]] ? p[@"name"] : nil;
                break;
            }
        }
        self.profileStatus.stringValue = activeName.length
            ? [NSString stringWithFormat:@"%@ · %@", [NSString stringWithFormat:RLPTr(@"当前：%@"), activeName], count]
            : count;
    }
    self.profileApplyButton.enabled = self.profiles.count > 0;
    self.profileDeleteButton.enabled = self.profiles.count > 0;
}

- (NSDictionary *)selectedProfile {
    const NSInteger row = self.profileTable.selectedRow;
    if (row >= 0 && row < (NSInteger)self.profiles.count) return self.profiles[(NSUInteger)row];
    if (self.profileActive.length) {
        for (NSDictionary *p in self.profiles) {
            id pid = p[@"id"];
            if ([pid isKindOfClass:[NSString class]] && [(NSString *)pid isEqualToString:self.profileActive]) return p;
        }
    }
    return nil;
}

- (void)reloadProfiles {
    if (![RLPCoreClient shared].started) {
        self.profiles = [NSMutableArray array];
        self.profileActive = @"";
        [self.profileTable reloadData];
        [self refreshProfileStatus];
        return;
    }
    const NSUInteger seq = ++self.profilesSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/profiles" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || seq != self_.profilesSeq) return;
        if (json && [json[@"ok"] boolValue] && [json[@"profiles"] isKindOfClass:[NSArray class]]) {
            self_.profiles = [(NSArray *)json[@"profiles"] mutableCopy];
            self_.profileActive = [json[@"active"] isKindOfClass:[NSString class]] ? json[@"active"] : @"";
            [self_.profileTable reloadData];
            NSInteger sel = -1;
            for (NSInteger i = 0; i < (NSInteger)self_.profiles.count; ++i) {
                id pid = self_.profiles[(NSUInteger)i][@"id"];
                if ([pid isKindOfClass:[NSString class]] && [(NSString *)pid isEqualToString:self_.profileActive]) { sel = i; break; }
            }
            if (sel < 0 && self_.profiles.count > 0) sel = 0;
            if (sel >= 0) [self_.profileTable selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)sel]
                                          byExtendingSelection:NO];
            [self_ refreshProfileStatus];
        } else {
            NSString *why = [json[@"error"] isKindOfClass:[NSString class]] ? json[@"error"] : @"";
            self_.profileStatus.textColor = [RLPTheme current].warn;
            self_.profileStatus.stringValue = why.length
                ? [NSString stringWithFormat:@"%@：%@", RLPTr(@"配置档读取失败"), why]
                : RLPTr(@"配置档读取失败");
        }
    }];
}

- (void)onProfileSave:(id)sender {
    (void)sender;
    if (![RLPCoreClient shared].started) { RLPToast(RLPTr(@"核心未启动")); return; }
    NSString *name = RLPAskText(RLPTr(@"保存为配置档"), RLPTr(@"保存"), @"",
                                RLPTr(@"配置档名称"), RLPTr(@"名称不能为空，最多 140 字节。"));
    if (!name.length) return;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:[NSString stringWithFormat:@"/api/profiles?save=%@", RLPEnc(name)]
                                  body:nil
                            completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (json && [json[@"ok"] boolValue]) {
            RLPToast([NSString stringWithFormat:RLPTr(@"已保存配置档：%@"), name]);
            [self_ reloadProfiles];
        } else {
            NSString *why = [json[@"error"] isKindOfClass:[NSString class]] ? json[@"error"] : @"";
            RLPToast([NSString stringWithFormat:@"%@ %@", RLPTr(@"保存失败"), why]);
        }
    }];
}

- (void)onProfileApply:(id)sender {
    (void)sender;
    NSDictionary *p = [self selectedProfile];
    if (!p) { RLPToast(RLPTr(@"先选中一个配置档")); return; }
    NSString *pid = [p[@"id"] isKindOfClass:[NSString class]] ? p[@"id"] : @"";
    if (!pid.length) return;
    NSString *name = [p[@"name"] isKindOfClass:[NSString class]] ? p[@"name"] : pid;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:[NSString stringWithFormat:@"/api/profiles?apply=%@", RLPEnc(pid)]
                                  body:nil
                            completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (json && [json[@"ok"] boolValue]) {
            const NSInteger skipped = [json[@"skipped"] isKindOfClass:[NSArray class]]
                ? (NSInteger)[(NSArray *)json[@"skipped"] count] : 0;
            RLPToast(skipped > 0
                ? [NSString stringWithFormat:RLPTr(@"已应用配置档：%@ · 有 %ld 项没有生效"), name, (long)skipped]
                : [NSString stringWithFormat:RLPTr(@"已应用配置档：%@"), name]);
            [self_ reloadSettings];
            [self_ reloadStatus];
            [self_ reloadEqPresets];
            [self_.eqView reload];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
            [self_ reloadProfiles];
        } else {
            NSString *why = [json[@"error"] isKindOfClass:[NSString class]] ? json[@"error"] : @"";
            RLPToast([NSString stringWithFormat:@"%@ %@", RLPTr(@"应用失败"), why]);
        }
    }];
}

- (void)onProfileDelete:(id)sender {
    (void)sender;
    NSDictionary *p = [self selectedProfile];
    if (!p) { RLPToast(RLPTr(@"先选中一个配置档")); return; }
    NSString *pid = [p[@"id"] isKindOfClass:[NSString class]] ? p[@"id"] : @"";
    if (!pid.length) return;
    NSString *name = [p[@"name"] isKindOfClass:[NSString class]] ? p[@"name"] : pid;
    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = [NSString stringWithFormat:RLPTr(@"删除配置档「%@」？"), name];
    a.informativeText = RLPTr(@"删除后无法恢复。");
    [a addButtonWithTitle:RLPTr(@"删除")];
    [a addButtonWithTitle:RLPTr(@"取消")];
    if ([a runModal] != NSAlertFirstButtonReturn) return;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:[NSString stringWithFormat:@"/api/profiles?delete=%@", RLPEnc(pid)]
                                  body:nil
                            completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (json && [json[@"ok"] boolValue]) {
            RLPToast([NSString stringWithFormat:RLPTr(@"已删除配置档：%@"), name]);
            [self_ reloadProfiles];
        } else {
            NSString *why = [json[@"error"] isKindOfClass:[NSString class]] ? json[@"error"] : @"";
            RLPToast([NSString stringWithFormat:@"%@ %@", RLPTr(@"删除失败"), why]);
        }
    }];
}

- (NSInteger)numberOfRowsInTableView:(NSTableView *)tableView {
    (void)tableView;
    return (NSInteger)self.profiles.count;
}

- (NSView *)tableView:(NSTableView *)tableView viewForTableColumn:(NSTableColumn *)tableColumn row:(NSInteger)row {
    (void)tableColumn;
    if (row < 0 || row >= (NSInteger)self.profiles.count) return nil;
    RLPTheme *t = [RLPTheme current];
    NSDictionary *p = self.profiles[(NSUInteger)row];
    NSTextField *label = (NSTextField *)[tableView makeViewWithIdentifier:@"wb.profile.cell" owner:self];
    if (!label) {
        label = RLPLabel(@"", t.body, t.text);
        label.identifier = @"wb.profile.cell";
        label.lineBreakMode = NSLineBreakByTruncatingTail;
        label.maximumNumberOfLines = 1;
    }
    NSString *name = [p[@"name"] isKindOfClass:[NSString class]] ? p[@"name"] : @"—";
    NSString *text = [NSString stringWithFormat:@"%@   ·   %@", name, RLPProfileSummary(p)];
    label.stringValue = text;
    label.toolTip = text;
    id pid = p[@"id"];
    const BOOL on = [pid isKindOfClass:[NSString class]] && [(NSString *)pid isEqualToString:self.profileActive];
    label.textColor = on ? t.accentText : t.text;
    return label;
}

#pragma mark - 播放台：PCM / DSD / 输出 响应式机架

- (void)buildStudioRack {
    RLPTheme *t = [RLPTheme current];
    self.rackHeaderRow = [[NSStackView alloc] init];
    self.rackHeaderRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.rackHeaderRow.alignment = NSLayoutAttributeCenterY;
    self.rackHeaderRow.spacing = 8;
    self.rackHeaderRow.identifier = @"wb.rack.header";
    NSTextField *rackTitle = [self sectionTitle:RLPWorkbenchBiText(@"处理与输出机架", @"Processing & Output Rack")];
    rackTitle.tag = 0;
    rackTitle.maximumNumberOfLines = 1;
    rackTitle.lineBreakMode = NSLineBreakByTruncatingTail;
    [rackTitle setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSTextField *rackSub = RLPLabel(RLPWorkbenchBiText(@"PCM 滤波 · DSD 调制 · 输出规格", @"PCM Filters · DSD Modulator · Output"), t.caption, t.mut);
    rackSub.tag = 1;
    rackSub.maximumNumberOfLines = 1;
    rackSub.lineBreakMode = NSLineBreakByTruncatingTail;
    [rackSub setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.headerLabels addObjectsFromArray:@[rackTitle, rackSub]];
    [self.rackHeaderRow addArrangedSubview:rackTitle];
    [self.rackHeaderRow addArrangedSubview:[[NSView alloc] init]];
    [self.rackHeaderRow addArrangedSubview:rackSub];
    [self addFullWidth:self.rackHeaderRow toStack:self.panelAB height:0];
    [self.langUpdaters addObject:^{
        rackTitle.stringValue = RLPWorkbenchBiText(@"处理与输出机架", @"Processing & Output Rack");
        rackSub.stringValue = RLPWorkbenchBiText(@"PCM 滤波 · DSD 调制 · 输出规格", @"PCM Filters · DSD Modulator · Output");
    }];

    self.rackStack = [[NSStackView alloc] init];
    self.rackStack.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.rackStack.alignment = NSLayoutAttributeLeading;
    self.rackStack.spacing = 12;
    self.rackStack.detachesHiddenViews = YES;
    self.rackStack.identifier = @"wb.rack";
    self.rackStack.translatesAutoresizingMaskIntoConstraints = NO;
    [self.rackStack setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.rackRow1 = [[NSStackView alloc] init];
    self.rackRow1.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.rackRow1.alignment = NSLayoutAttributeTop;
    self.rackRow1.distribution = NSStackViewDistributionFillEqually;
    self.rackRow1.spacing = 12;
    [self.rackRow1 setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.rackRow2 = [[NSStackView alloc] init];
    self.rackRow2.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.rackRow2.alignment = NSLayoutAttributeTop;
    self.rackRow2.distribution = NSStackViewDistributionFillEqually;
    self.rackRow2.spacing = 12;
    self.rackRow2.hidden = YES;
    [self.rackRow2 setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.rackPCM = [self buildRackPCMColumn];
    self.rackDSD = [self buildRackDSDColumn];
    self.rackOutput = [self buildRackOutputColumn];
    self.rackColumns = 3;
    [self.rackWidthConstraints removeAllObjects];
    // 行先接入 rackStack，再激活列宽约束；否则 col 与 rackStack 尚无共同祖先。
    [self.rackStack addArrangedSubview:self.rackRow1];
    [self.rackStack addArrangedSubview:self.rackRow2];
    for (NSView *col in @[self.rackPCM, self.rackDSD, self.rackOutput]) {
        [col setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [self.rackRow1 addArrangedSubview:col];
        [col.widthAnchor constraintLessThanOrEqualToAnchor:self.rackStack.widthAnchor].active = YES;
        NSLayoutConstraint *eqW = [col.widthAnchor constraintEqualToAnchor:self.rackStack.widthAnchor];
        eqW.priority = NSLayoutPriorityDefaultHigh;
        eqW.active = NO;
        [self.rackWidthConstraints addObject:eqW];
    }
    [self.rackRow1.widthAnchor constraintEqualToAnchor:self.rackStack.widthAnchor].active = YES;
    [self.rackRow2.widthAnchor constraintEqualToAnchor:self.rackStack.widthAnchor].active = YES;

    [self addFullWidth:self.rackStack toStack:self.panelAB height:0];
}

- (NSView *)buildRackPCMColumn {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.rack.pcm"];
    NSStackView *col = [[NSStackView alloc] init];
    col.orientation = NSUserInterfaceLayoutOrientationVertical;
    col.alignment = NSLayoutAttributeLeading;
    col.spacing = 8;
    col.detachesHiddenViews = YES;
    col.edgeInsets = NSEdgeInsetsMake(12, 12, 12, 12);
    col.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:col];
    [NSLayoutConstraint activateConstraints:@[
        [col.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [col.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [col.topAnchor constraintEqualToAnchor:card.topAnchor],
        [col.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSStackView *head = [[NSStackView alloc] init];
    head.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    head.alignment = NSLayoutAttributeCenterY;
    NSTextField *ti = [self sectionTitle:RLPTr(@"PCM 滤波")];
    [ti setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.pcmSlotSeg = [NSSegmentedControl segmentedControlWithLabels:@[@"1x", @"Nx"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(onPcmSlotChanged:)];
    self.pcmSlotSeg.identifier = @"wb.pcm.slot";
    self.pcmSlotSeg.selectedSegment = 0;
    self.pcmAdvToggle = [NSButton buttonWithTitle:RLPTr(@"高级 ▸") target:self action:@selector(onPcmAdvToggle:)];
    self.pcmAdvToggle.bezelStyle = NSBezelStyleInline;
    self.pcmAdvToggle.identifier = @"wb.pcm.adv.toggle";
    [head addArrangedSubview:ti];
    [head addArrangedSubview:self.pcmSlotSeg];
    [head addArrangedSubview:[[NSView alloc] init]];
    [head addArrangedSubview:self.pcmAdvToggle];
    [col addArrangedSubview:head];
    [head.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.pcmSlotsSummary = RLPLabel(@"1x: — · Nx: —", t.caption, t.mut);
    self.pcmSlotsSummary.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.pcmSlotsSummary setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [col addArrangedSubview:self.pcmSlotsSummary];
    [self.pcmSlotsSummary.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.filterQuick = [[NSStackView alloc] init];
    self.filterQuick.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.filterQuick.alignment = NSLayoutAttributeLeading;
    self.filterQuick.spacing = 4;
    self.filterQuick.detachesHiddenViews = YES;
    self.filterQuickRow1 = [[NSStackView alloc] init];
    self.filterQuickRow1.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.filterQuickRow1.distribution = NSStackViewDistributionFillEqually;
    self.filterQuickRow1.spacing = 4;
    self.filterQuickRow2 = [[NSStackView alloc] init];
    self.filterQuickRow2.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    self.filterQuickRow2.distribution = NSStackViewDistributionFillEqually;
    self.filterQuickRow2.spacing = 4;
    self.filterQuickRow2.hidden = YES;
    [self.filterQuick addArrangedSubview:self.filterQuickRow1];
    [self.filterQuick addArrangedSubview:self.filterQuickRow2];
    [self.filterQuickRow1.widthAnchor constraintEqualToAnchor:self.filterQuick.widthAnchor].active = YES;
    [self.filterQuickRow2.widthAnchor constraintEqualToAnchor:self.filterQuick.widthAnchor].active = YES;
    [col addArrangedSubview:self.filterQuick];
    [self.filterQuick.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.filterAll = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.filterAll.target = self;
    self.filterAll.action = @selector(onFilterAllChanged:);
    self.filterAll.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.filterAll);
    [col addArrangedSubview:self.filterAll];
    [self.filterAll.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;
    NSButton *filterDetail = [NSButton buttonWithTitle:RLPTr(@"滤波器详情") target:self action:@selector(showFilterDetails:)];
    filterDetail.identifier = @"wb.filter.details";
    [col addArrangedSubview:filterDetail];

    NSStackView *searchPhase = [[NSStackView alloc] init];
    searchPhase.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    searchPhase.spacing = 6;
    self.filterSearch = [[NSSearchField alloc] initWithFrame:NSZeroRect];
    self.filterSearch.placeholderString = RLPTr(@"搜索滤波名");
    self.filterSearch.identifier = @"wb.filtersearch";
    self.filterSearch.target = self;
    self.filterSearch.action = @selector(onFilterSearch:);
    self.filterSearch.font = t.small;
    [self.filterSearch setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.phaseSeg = [NSSegmentedControl segmentedControlWithLabels:@[RLPTr(@"线性"), RLPTr(@"最小"), RLPTr(@"混合")]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(onPhaseChanged:)];
    self.phaseSeg.identifier = @"wb.phase";
    self.phaseSeg.controlSize = NSControlSizeSmall;
    self.phaseSeg.font = t.small;
    [self.phaseSeg setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [searchPhase addArrangedSubview:self.filterSearch];
    [searchPhase addArrangedSubview:self.phaseSeg];
    [col addArrangedSubview:searchPhase];
    [searchPhase.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.twoStageCheck = [NSButton checkboxWithTitle:RLPTr(@"两段式升频") target:self action:@selector(onTwoStageChanged:)];
    self.twoStageCheck.identifier = @"wb.twostage";
    self.twoStageCheck.font = t.small;
    self.twoStageCheck.toolTip = RLPTr(@"两段式升频偏好：实际是否走两段级联由采样率比与 plan_resampler() 实时决定");
    [self.twoStageCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [col addArrangedSubview:self.twoStageCheck];
    [self.twoStageCheck.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    NSStackView *shaperRow = [[NSStackView alloc] init];
    shaperRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    shaperRow.spacing = 6;
    self.shaperPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.shaperPopup.target = self;
    self.shaperPopup.action = @selector(onShaperChanged:);
    self.shaperPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.shaperPopup);
    [self.shaperPopup addItemsWithTitles:@[@"auto", @"none", @"NS1", @"NS4", @"NS5", @"NS9", @"LNS15", @"TPDF"]];
    NSTextField *shaperLab = [self inlineLabel:RLPTr(@"抖动")];
    [shaperRow addArrangedSubview:shaperLab];
    [shaperRow addArrangedSubview:self.shaperPopup];
    [col addArrangedSubview:shaperRow];
    [shaperRow.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    // 手动覆盖提示 + 恢复预设值按钮
    NSStackView *ovRow = [[NSStackView alloc] init];
    ovRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    ovRow.spacing = 6;
    self.filterOverrideLabel = RLPLabel(RLPTr(@"跟随滤波器预设"), t.caption, t.mut);
    self.filterOverrideLabel.identifier = @"wb.filter.override";
    self.filterOverrideLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.filterOverrideLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.filterResetButton = [NSButton buttonWithTitle:RLPTr(@"恢复预设值") target:self action:@selector(onFilterResetOverride:)];
    self.filterResetButton.bezelStyle = NSBezelStyleRounded;
    self.filterResetButton.controlSize = NSControlSizeSmall;
    self.filterResetButton.identifier = @"wb.filter.reset";
    self.filterResetButton.font = t.small;
    self.filterResetButton.enabled = NO;
    [ovRow addArrangedSubview:self.filterOverrideLabel];
    [ovRow addArrangedSubview:self.filterResetButton];
    [col addArrangedSubview:ovRow];
    [ovRow.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    // PCM 高级参数折叠区
    self.pcmAdvBox = [[NSStackView alloc] init];
    self.pcmAdvBox.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.pcmAdvBox.alignment = NSLayoutAttributeLeading;
    self.pcmAdvBox.spacing = 6;
    self.pcmAdvBox.hidden = YES;

    self.phaseOverridePopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.phaseOverridePopup.identifier = @"wb.phaseoverride";
    self.phaseOverridePopup.font = t.small;
    self.phaseOverridePopup.target = self;
    self.phaseOverridePopup.action = @selector(onPhaseOverrideChanged:);
    NSArray *poTitles = @[RLPTr(@"跟随预设"), @"linear", @"minimum", @"intermediate"];
    NSArray *poVals = @[@"", @"linear", @"minimum", @"intermediate"];
    for (NSUInteger i = 0; i < poTitles.count; ++i) {
        [self.phaseOverridePopup addItemWithTitle:poTitles[i]];
        [[self.phaseOverridePopup lastItem] setRepresentedObject:poVals[i]];
    }

    self.tapsPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.tapsPopup.identifier = @"wb.taps";
    self.tapsPopup.target = self;
    self.tapsPopup.action = @selector(onTapsChanged:);
    self.tapsPopup.font = t.small;
    self.tapsPopup.toolTip = RLPTr(@"标称原型抽头预算（0 = 跟随预设；若预设指定每输入抽头地板 tapsPerInput，实际总抽头按每相 T × L 展开）");
    [self.tapsPopup addItemsWithTitles:@[RLPTr(@"跟随预设 (0)"), @"4095", @"32767", @"262143", @"1048575"]];

    self.attenPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.attenPopup.identifier = @"wb.atten";
    self.attenPopup.target = self;
    self.attenPopup.action = @selector(onAttenChanged:);
    self.attenPopup.font = t.small;
    [self.attenPopup addItemsWithTitles:@[RLPTr(@"跟随预设 (0)"), @"120", @"160", @"180", @"220"]];

    self.transitionPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.transitionPopup.identifier = @"wb.transition";
    self.transitionPopup.target = self;
    self.transitionPopup.action = @selector(onTransitionChanged:);
    self.transitionPopup.font = t.small;
    [self.transitionPopup addItemsWithTitles:@[RLPTr(@"跟随预设 (0)"), @"0.02", @"0.04", @"0.08", @"0.15"]];

    self.ispCheck = [NSButton checkboxWithTitle:RLPTr(@"ISP 峰值预衰减") target:self action:@selector(onIspChanged:)];
    self.ispCheck.identifier = @"wb.isp";
    self.ispCheck.font = t.small;
    [self.ispCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    for (NSArray *pair in @[@[@"相位覆盖", self.phaseOverridePopup],
                            @[@"抽头预算", self.tapsPopup],
                            @[@"阻带衰减", self.attenPopup],
                            @[@"过渡带", self.transitionPopup]]) {
        NSString *rawKey = pair[0];
        NSPopUpButton *pop = pair[1];
        RLPWorkbenchMakePopupTruncate(pop);
        NSStackView *r = [[NSStackView alloc] init];
        r.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        r.spacing = 6;
        NSTextField *lab = [self inlineLabel:RLPTr(rawKey)];
        [r addArrangedSubview:lab];
        [r addArrangedSubview:pop];
        [self.pcmAdvBox addArrangedSubview:r];
        [r.widthAnchor constraintLessThanOrEqualToAnchor:self.pcmAdvBox.widthAnchor].active = YES;
        [self.langUpdaters addObject:^{ lab.stringValue = RLPTr(rawKey); }];
    }
    [self.pcmAdvBox addArrangedSubview:self.ispCheck];
    [col addArrangedSubview:self.pcmAdvBox];
    [self.pcmAdvBox.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"PCM 滤波");
        s.pcmAdvToggle.title = s.pcmAdvExpanded ? RLPTr(@"收起 ▾") : RLPTr(@"高级 ▸");
        s.filterSearch.placeholderString = RLPTr(@"搜索滤波名");
        [s.phaseSeg setLabel:RLPTr(@"线性") forSegment:0];
        [s.phaseSeg setLabel:RLPTr(@"最小") forSegment:1];
        [s.phaseSeg setLabel:RLPTr(@"混合") forSegment:2];
        s.twoStageCheck.title = RLPTr(@"两段式升频");
        shaperLab.stringValue = RLPTr(@"抖动");
        s.filterResetButton.title = RLPTr(@"恢复预设值");
        if (s.phaseOverridePopup.numberOfItems > 0) [s.phaseOverridePopup itemAtIndex:0].title = RLPTr(@"跟随预设");
        if (s.tapsPopup.numberOfItems > 0) [s.tapsPopup itemAtIndex:0].title = RLPTr(@"跟随预设 (0)");
        if (s.attenPopup.numberOfItems > 0) [s.attenPopup itemAtIndex:0].title = RLPTr(@"跟随预设 (0)");
        if (s.transitionPopup.numberOfItems > 0) [s.transitionPopup itemAtIndex:0].title = RLPTr(@"跟随预设 (0)");
        s.ispCheck.title = RLPTr(@"ISP 峰值预衰减");
    }];
    return card;
}

- (NSView *)buildRackDSDColumn {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.rack.dsd"];
    NSStackView *col = [[NSStackView alloc] init];
    col.orientation = NSUserInterfaceLayoutOrientationVertical;
    col.alignment = NSLayoutAttributeLeading;
    col.spacing = 8;
    col.detachesHiddenViews = YES;
    col.edgeInsets = NSEdgeInsetsMake(12, 12, 12, 12);
    col.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:col];
    [NSLayoutConstraint activateConstraints:@[
        [col.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [col.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [col.topAnchor constraintEqualToAnchor:card.topAnchor],
        [col.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSStackView *head = [[NSStackView alloc] init];
    head.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    head.alignment = NSLayoutAttributeCenterY;
    NSTextField *ti = [self sectionTitle:RLPTr(@"DSD 调制")];
    [ti setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.dsdAdvToggle = [NSButton buttonWithTitle:RLPTr(@"高级 ▸") target:self action:@selector(onDsdAdvToggle:)];
    self.dsdAdvToggle.bezelStyle = NSBezelStyleInline;
    self.dsdAdvToggle.identifier = @"wb.dsd.adv.toggle";
    [head addArrangedSubview:ti];
    [head addArrangedSubview:[[NSView alloc] init]];
    [head addArrangedSubview:self.dsdAdvToggle];
    [col addArrangedSubview:head];
    [head.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.sdmFilt1Popup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.sdmFilt1Popup.identifier = @"wb.sdmfilt";
    self.sdmFilt1Popup.font = t.small;
    self.sdmFilt1Popup.target = self;
    self.sdmFilt1Popup.action = @selector(onSdmFilt1Changed:);
    RLPWorkbenchMakePopupTruncate(self.sdmFilt1Popup);

    self.sdmFiltNxPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.sdmFiltNxPopup.identifier = @"wb.sdmfiltnx";
    self.sdmFiltNxPopup.font = t.small;
    self.sdmFiltNxPopup.target = self;
    self.sdmFiltNxPopup.action = @selector(onSdmFiltNxChanged:);
    RLPWorkbenchMakePopupTruncate(self.sdmFiltNxPopup);

    NSTextField *sdm1xLab = [self inlineLabel:RLPTr(@"SDM 1x 滤波")];
    [col addArrangedSubview:sdm1xLab];
    [col addArrangedSubview:self.sdmFilt1Popup];
    [self.sdmFilt1Popup.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;
    NSTextField *sdmNxLab = [self inlineLabel:RLPTr(@"SDM Nx 滤波")];
    [col addArrangedSubview:sdmNxLab];
    [col addArrangedSubview:self.sdmFiltNxPopup];
    [self.sdmFiltNxPopup.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.modFamilyPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.modFamilyPopup.target = self;
    self.modFamilyPopup.action = @selector(onModFamilyChanged:);
    self.modFamilyPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.modFamilyPopup);
    [self.modFamilyPopup addItemsWithTitles:@[@"dsd", @"chebyshev", @"ec", @"ahm"]];

    self.modOrderPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.modOrderPopup.target = self;
    self.modOrderPopup.action = @selector(onModOrderChanged:);
    self.modOrderPopup.identifier = @"wb.modorder";
    self.modOrderPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.modOrderPopup);
    [self.modOrderPopup addItemsWithTitles:@[@"5", @"6", @"7", @"8", @"9"]];
    self.modOrderPopup.enabled = NO;
    self.modFamilyPopup.enabled = NO;

    NSStackView *modRow = [[NSStackView alloc] init];
    modRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    modRow.spacing = 6;
    NSTextField *modLab = [self inlineLabel:RLPTr(@"调制器")];
    NSTextField *orderLab = [self inlineLabel:RLPTr(@"阶数")];
    [modRow addArrangedSubview:modLab];
    [modRow addArrangedSubview:self.modFamilyPopup];
    [modRow addArrangedSubview:orderLab];
    [modRow addArrangedSubview:self.modOrderPopup];
    [col addArrangedSubview:modRow];
    [modRow.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    // DSD 高级参数折叠区
    self.dsdAdvBox = [[NSStackView alloc] init];
    self.dsdAdvBox.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.dsdAdvBox.alignment = NSLayoutAttributeLeading;
    self.dsdAdvBox.spacing = 6;
    self.dsdAdvBox.hidden = YES;

    self.directSdmCheck = [NSButton checkboxWithTitle:RLPTr(@"DSD 直通（DirectSDM）") target:self action:@selector(onDirectSdmChanged:)];
    self.directSdmCheck.identifier = @"wb.directsdm";
    self.directSdmCheck.font = t.small;
    [self.directSdmCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.modCutPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.modCutPopup.font = t.small;
    self.modCutPopup.target = self;
    self.modCutPopup.action = @selector(onModCutChanged:);
    [self.modCutPopup addItemsWithTitles:@[@"0", @"100", @"120", @"160", @"200"]];

    self.ahmBitsPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.ahmBitsPopup.font = t.small;
    self.ahmBitsPopup.target = self;
    self.ahmBitsPopup.action = @selector(onAhmBitsChanged:);
    [self.ahmBitsPopup addItemsWithTitles:@[@"6", @"8"]];

    self.dsdKindPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.dsdKindPopup.font = t.small;
    self.dsdKindPopup.target = self;
    self.dsdKindPopup.action = @selector(onDsdKindChanged:);
    [self.dsdKindPopup addItemsWithTitles:@[@"fir", @"iir", @"cic"]];

    self.dsdConvPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.dsdConvPopup.font = t.small;
    self.dsdConvPopup.target = self;
    self.dsdConvPopup.action = @selector(onDsdConvChanged:);
    [self.dsdConvPopup addItemsWithTitles:@[@"narrow", @"wide", @"xfi"]];

    self.dsd2StageCheck = [NSButton checkboxWithTitle:RLPTr(@"DSD 两段抽取") target:self action:@selector(onDsd2StageChanged:)];
    self.dsd2StageCheck.font = t.small;
    [self.dsd2StageCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    [self.dsdAdvBox addArrangedSubview:self.directSdmCheck];
    for (NSArray *pair in @[@[@"整形拐点 kHz", self.modCutPopup],
                            @[@"AHM 位数", self.ahmBitsPopup],
                            @[@"DSD 抽取器", self.dsdKindPopup],
                            @[@"DSD 通带", self.dsdConvPopup]]) {
        NSString *rawKey = pair[0];
        NSPopUpButton *pop = pair[1];
        RLPWorkbenchMakePopupTruncate(pop);
        NSStackView *r = [[NSStackView alloc] init];
        r.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        r.spacing = 6;
        NSTextField *lab = [self inlineLabel:RLPTr(rawKey)];
        [r addArrangedSubview:lab];
        [r addArrangedSubview:pop];
        [self.dsdAdvBox addArrangedSubview:r];
        [r.widthAnchor constraintLessThanOrEqualToAnchor:self.dsdAdvBox.widthAnchor].active = YES;
        [self.langUpdaters addObject:^{ lab.stringValue = RLPTr(rawKey); }];
    }
    [self.dsdAdvBox addArrangedSubview:self.dsd2StageCheck];
    [col addArrangedSubview:self.dsdAdvBox];
    [self.dsdAdvBox.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"DSD 调制");
        s.dsdAdvToggle.title = s.dsdAdvExpanded ? RLPTr(@"收起 ▾") : RLPTr(@"高级 ▸");
        sdm1xLab.stringValue = RLPTr(@"SDM 1x 滤波");
        sdmNxLab.stringValue = RLPTr(@"SDM Nx 滤波");
        modLab.stringValue = RLPTr(@"调制器");
        orderLab.stringValue = RLPTr(@"阶数");
        s.directSdmCheck.title = RLPTr(@"DSD 直通（DirectSDM）");
        s.dsd2StageCheck.title = RLPTr(@"DSD 两段抽取");
    }];
    return card;
}

- (NSView *)buildRackOutputColumn {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.rack.output"];
    NSStackView *col = [[NSStackView alloc] init];
    col.orientation = NSUserInterfaceLayoutOrientationVertical;
    col.alignment = NSLayoutAttributeLeading;
    col.spacing = 8;
    col.detachesHiddenViews = YES;
    col.edgeInsets = NSEdgeInsetsMake(12, 12, 12, 12);
    col.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:col];
    [NSLayoutConstraint activateConstraints:@[
        [col.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [col.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [col.topAnchor constraintEqualToAnchor:card.topAnchor],
        [col.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSStackView *head = [[NSStackView alloc] init];
    head.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    head.alignment = NSLayoutAttributeCenterY;
    NSTextField *ti = [self sectionTitle:RLPTr(@"输出规格")];
    [ti setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.moreToggle = [NSButton buttonWithTitle:RLPTr(@"高级 ▸") target:self action:@selector(onMoreToggle:)];
    self.moreToggle.bezelStyle = NSBezelStyleInline;
    self.moreToggle.identifier = @"wb.output.adv.toggle";
    // 兼容旧测试 B9 检查 wb.more.toggle
    NSButton *compatMore = [NSButton buttonWithTitle:@"" target:self action:@selector(onMoreToggle:)];
    compatMore.identifier = @"wb.more.toggle";
    compatMore.hidden = YES;
    [head addArrangedSubview:ti];
    [head addArrangedSubview:compatMore];
    [head addArrangedSubview:[[NSView alloc] init]];
    [head addArrangedSubview:self.moreToggle];
    [col addArrangedSubview:head];
    [head.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.dsdSeg = [NSSegmentedControl segmentedControlWithLabels:@[@"PCM", @"DSD64", @"128", @"256", @"512"]
        trackingMode:NSSegmentSwitchTrackingSelectOne target:self action:@selector(onDsdChanged:)];
    self.dsdSeg.identifier = @"wb.dsd";
    self.dsdSeg.controlSize = NSControlSizeSmall;
    self.dsdSeg.font = t.small;
    [self.dsdSeg setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [col addArrangedSubview:self.dsdSeg];
    [self.dsdSeg.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.ratePopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.ratePopup.target = self;
    self.ratePopup.action = @selector(onRateChanged:);
    self.ratePopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.ratePopup);

    self.rateFamilyPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.rateFamilyPopup.identifier = @"wb.ratefamily";
    self.rateFamilyPopup.target = self;
    self.rateFamilyPopup.action = @selector(onRateFamilyChanged:);
    self.rateFamilyPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.rateFamilyPopup);
    NSArray *rfTitles = @[RLPTr(@"优先同族 (prefer)"), RLPTr(@"严格同族 (strict)"), RLPTr(@"兼容回退 (compatible)")];
    NSArray *rfVals = @[@"prefer", @"strict", @"compatible"];
    for (NSUInteger i = 0; i < rfTitles.count; ++i) {
        [self.rateFamilyPopup addItemWithTitle:rfTitles[i]];
        [[self.rateFamilyPopup lastItem] setRepresentedObject:rfVals[i]];
    }

    NSStackView *rateRow = [[NSStackView alloc] init];
    rateRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    rateRow.spacing = 6;
    NSTextField *rateLab = [self inlineLabel:RLPTr(@"采样率")];
    [rateRow addArrangedSubview:rateLab];
    [rateRow addArrangedSubview:self.ratePopup];
    [col addArrangedSubview:rateRow];
    [rateRow.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    NSStackView *rfRow = [[NSStackView alloc] init];
    rfRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    rfRow.spacing = 6;
    NSTextField *rfLab = [self inlineLabel:RLPTr(@"率族")];
    [rfRow addArrangedSubview:rfLab];
    [rfRow addArrangedSubview:self.rateFamilyPopup];
    [col addArrangedSubview:rfRow];
    [rfRow.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    self.devicePopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.devicePopup.identifier = @"wb.device";
    self.devicePopup.target = self;
    self.devicePopup.action = @selector(onDeviceChanged:);
    self.devicePopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.devicePopup);
    [col addArrangedSubview:self.devicePopup];
    self.devicePopupWidthConstraint = [self.devicePopup.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24];
    self.devicePopupWidthConstraint.active = YES;
    [self populateDevicePopups];

    self.upnpWrap = [[NSStackView alloc] init];
    self.upnpWrap.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.upnpWrap.alignment = NSLayoutAttributeLeading;
    self.upnpWrap.spacing = 4;
    self.upnpWrap.identifier = @"wb.upnp.wrap";

    NSStackView *upnpRow = [[NSStackView alloc] init];
    upnpRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    upnpRow.alignment = NSLayoutAttributeCenterY;
    upnpRow.spacing = 6;

    self.upnpLabel = [self inlineLabel:RLPTr(@"目标渲染器")];
    [self.upnpLabel setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.upnpLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultHigh forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.upnpDevicePopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.upnpDevicePopup.identifier = @"wb.upnp.device";
    self.upnpDevicePopup.target = self;
    self.upnpDevicePopup.action = @selector(onDeviceChanged:);
    self.upnpDevicePopup.font = t.small;
    self.upnpDevicePopup.toolTip = RLPTr(@"目标渲染器（UPnP / DLNA）");
    RLPWorkbenchMakePopupTruncate(self.upnpDevicePopup);
    [self.upnpDevicePopup setContentHuggingPriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.upnpScanBtn = RLPSymbolButton(@"arrow.clockwise", RLPTr(@"重新发现"), self, @selector(onRefreshUpnpDevicesClicked:));
    self.upnpScanBtn.identifier = @"wb.upnp.scan";
    self.upnpScanBtn.keyEquivalent = @"";
    self.upnpScanBtn.refusesFirstResponder = YES;
    self.upnpScanBtn.contentTintColor = t.text;
    [self.upnpScanBtn.widthAnchor constraintEqualToConstant:24].active = YES;
    [self.upnpScanBtn.heightAnchor constraintEqualToConstant:24].active = YES;
    [self.upnpScanBtn setContentHuggingPriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];
    [self.upnpScanBtn setContentCompressionResistancePriority:NSLayoutPriorityRequired forOrientation:NSLayoutConstraintOrientationHorizontal];

    [upnpRow addArrangedSubview:self.upnpLabel];
    [upnpRow addArrangedSubview:self.upnpDevicePopup];
    [upnpRow addArrangedSubview:self.upnpScanBtn];

    self.upnpStatusLabel = RLPLabel(RLPTr(@"点「重新发现」扫描局域网里的 MediaRenderer"),
                                    [NSFont systemFontOfSize:10.5], t.mut);
    self.upnpStatusLabel.identifier = @"wb.upnp.msg";
    self.upnpStatusLabel.maximumNumberOfLines = 2;
    self.upnpStatusLabel.lineBreakMode = NSLineBreakByWordWrapping;
    [self.upnpStatusLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    [self.upnpWrap addArrangedSubview:upnpRow];
    [self.upnpWrap addArrangedSubview:self.upnpStatusLabel];
    [upnpRow.widthAnchor constraintEqualToAnchor:self.upnpWrap.widthAnchor].active = YES;
    [self.upnpStatusLabel.widthAnchor constraintLessThanOrEqualToAnchor:self.upnpWrap.widthAnchor].active = YES;

    self.upnpWrap.hidden = YES;
    [col addArrangedSubview:self.upnpWrap];
    self.upnpWrapWidthConstraint = [self.upnpWrap.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-24];
    [self populateUpnpPopups];

    NSStackView *beRow = [[NSStackView alloc] init];
    beRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    beRow.spacing = 6;
    self.backendPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.backendPopup.identifier = @"wb.backend";
    self.backendPopup.target = self;
    self.backendPopup.action = @selector(onBackendChanged:);
    self.backendPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.backendPopup);
    [self.backendPopup addItemsWithTitles:@[RLPTr(@"硬件直通（独占）"), RLPTr(@"系统混音（共享）"), RLPTr(@"UPnP 投放")]];
    self.hogCheck = [NSButton checkboxWithTitle:RLPTr(@"独占 Hog") target:self action:@selector(onHogChanged:)];
    self.hogCheck.identifier = @"wb.hog";
    self.hogCheck.font = t.small;
    [self.hogCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    [beRow addArrangedSubview:self.backendPopup];
    [beRow addArrangedSubview:self.hogCheck];
    [col addArrangedSubview:beRow];
    [beRow.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    // 官方预设四档
    NSStackView *preRow = [[NSStackView alloc] init];
    preRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    preRow.distribution = NSStackViewDistributionFillEqually;
    preRow.spacing = 4;
    [preRow setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    NSArray *presets = @[@[@"bitperfect", RLPTr(@"直通")], @[@"pcm", @"PCM"],
                         @[@"dsd", @"DSD"], @[@"pcm2dsd", @"PCM→DSD"]];
    NSButton *bpBtn = nil;
    for (NSArray *p in presets) {
        NSButton *b = [NSButton buttonWithTitle:p[1] target:self action:@selector(onPresetApply:)];
        b.bezelStyle = NSBezelStyleRounded;
        b.controlSize = NSControlSizeSmall;
        b.identifier = p[0];
        b.font = [NSFont systemFontOfSize:10];
        if ([b.cell isKindOfClass:[NSButtonCell class]]) {
            ((NSButtonCell *)b.cell).lineBreakMode = NSLineBreakByTruncatingTail;
        }
        [b setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [preRow addArrangedSubview:b];
        if ([p[0] isEqualToString:@"bitperfect"]) bpBtn = b;
    }
    [col addArrangedSubview:preRow];
    [preRow.widthAnchor constraintEqualToAnchor:col.widthAnchor constant:-24].active = YES;

    // 输出高级参数折叠区
    self.outputAdvBox = [[NSStackView alloc] init];
    self.outputAdvBox.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.outputAdvBox.alignment = NSLayoutAttributeLeading;
    self.outputAdvBox.spacing = 6;
    self.outputAdvBox.hidden = YES;

    self.bitsPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.bitsPopup.identifier = @"wb.bits";
    self.bitsPopup.target = self;
    self.bitsPopup.action = @selector(onBitsChanged:);
    self.bitsPopup.font = t.small;
    [self.bitsPopup addItemsWithTitles:@[RLPTr(@"跟随源 (-1)"), @"16 bit", @"24 bit", @"32 bit"]];

    self.bufferPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.bufferPopup.identifier = @"wb.buffer";
    self.bufferPopup.target = self;
    self.bufferPopup.action = @selector(onBufferChanged:);
    self.bufferPopup.font = t.small;
    [self.bufferPopup addItemsWithTitles:@[@"50", @"100", @"200", @"500", @"1000"]];

    self.channelsPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.channelsPopup.font = t.small;
    self.channelsPopup.target = self;
    self.channelsPopup.action = @selector(onChannelsChanged:);
    [self.channelsPopup addItemsWithTitles:@[@"0", @"1", @"2", @"6", @"8"]];

    self.rgModePopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.rgModePopup.font = t.small;
    self.rgModePopup.target = self;
    self.rgModePopup.action = @selector(onRgModeChanged:);
    [self.rgModePopup addItemsWithTitles:@[@"off", @"track", @"album"]];

    self.loudnessCheck = [NSButton checkboxWithTitle:RLPTr(@"响度补偿") target:self action:@selector(onLoudnessChanged:)];
    self.loudnessCheck.font = t.small;
    [self.loudnessCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.irGpuCheck = [NSButton checkboxWithTitle:RLPTr(@"Metal 卷积（只保留，效果差）") target:self action:@selector(onIrGpuChanged:)];
    self.irGpuCheck.font = t.small;
    [self.irGpuCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    for (NSArray *pair in @[@[@"输出位深", self.bitsPopup],
                            @[@"缓冲 ms", self.bufferPopup],
                            @[@"声道数", self.channelsPopup],
                            @[@"ReplayGain", self.rgModePopup]]) {
        NSString *rawKey = pair[0];
        NSPopUpButton *pop = pair[1];
        RLPWorkbenchMakePopupTruncate(pop);
        NSStackView *r = [[NSStackView alloc] init];
        r.orientation = NSUserInterfaceLayoutOrientationHorizontal;
        r.spacing = 6;
        NSTextField *lab = [self inlineLabel:RLPTr(rawKey)];
        [r addArrangedSubview:lab];
        [r addArrangedSubview:pop];
        [self.outputAdvBox addArrangedSubview:r];
        [r.widthAnchor constraintLessThanOrEqualToAnchor:self.outputAdvBox.widthAnchor].active = YES;
        if (![rawKey isEqualToString:@"ReplayGain"]) {
            [self.langUpdaters addObject:^{ lab.stringValue = RLPTr(rawKey); }];
        }
    }
    NSStackView *chkRow = [[NSStackView alloc] init];
    chkRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    chkRow.spacing = 8;
    [chkRow addArrangedSubview:self.loudnessCheck];
    [chkRow addArrangedSubview:self.irGpuCheck];
    [self.outputAdvBox addArrangedSubview:chkRow];
    [chkRow.widthAnchor constraintLessThanOrEqualToAnchor:self.outputAdvBox.widthAnchor].active = YES;
    [col addArrangedSubview:self.outputAdvBox];
    [self.outputAdvBox.widthAnchor constraintLessThanOrEqualToAnchor:col.widthAnchor constant:-24].active = YES;
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"输出规格");
        s.moreToggle.title = s.outputAdvExpanded ? RLPTr(@"收起 ▾") : RLPTr(@"高级 ▸");
        rateLab.stringValue = RLPTr(@"采样率");
        rfLab.stringValue = RLPTr(@"率族");
        if (s.rateFamilyPopup.numberOfItems >= 3) {
            [s.rateFamilyPopup itemAtIndex:0].title = RLPTr(@"优先同族 (prefer)");
            [s.rateFamilyPopup itemAtIndex:1].title = RLPTr(@"严格同族 (strict)");
            [s.rateFamilyPopup itemAtIndex:2].title = RLPTr(@"兼容回退 (compatible)");
        }
        if (s.backendPopup.numberOfItems >= 3) {
            [s.backendPopup itemAtIndex:0].title = RLPTr(@"硬件直通（独占）");
            [s.backendPopup itemAtIndex:1].title = RLPTr(@"系统混音（共享）");
            [s.backendPopup itemAtIndex:2].title = RLPTr(@"UPnP 投放");
        }
        s.upnpLabel.stringValue = RLPTr(@"目标渲染器");
        s.upnpDevicePopup.toolTip = RLPTr(@"目标渲染器（UPnP / DLNA）");
        s.upnpScanBtn.toolTip = RLPTr(@"重新发现");
        [s refreshUpnpStatusText];
        s.hogCheck.title = RLPTr(@"独占 Hog");
        if (bpBtn) bpBtn.title = RLPTr(@"直通");
        if (s.bitsPopup.numberOfItems > 0) [s.bitsPopup itemAtIndex:0].title = RLPTr(@"跟随源 (-1)");
        s.loudnessCheck.title = RLPTr(@"响度补偿");
        s.irGpuCheck.title = RLPTr(@"Metal 卷积（只保留，效果差）");
    }];
    return card;
}

#pragma mark - 播放台：快捷 EQ 入口（复用 /api/peq 与 /api/peq/preset）

- (void)buildQuickEqBar {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.quickeq"];
    NSStackView *inner = [[NSStackView alloc] init];
    inner.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    inner.alignment = NSLayoutAttributeCenterY;
    inner.spacing = 10;
    inner.edgeInsets = NSEdgeInsetsMake(10, 14, 10, 14);
    inner.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:inner];
    [NSLayoutConstraint activateConstraints:@[
        [inner.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [inner.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [inner.topAnchor constraintEqualToAnchor:card.topAnchor],
        [inner.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSTextField *ti = [self sectionTitle:RLPTr(@"快捷 EQ")];
    ti.lineBreakMode = NSLineBreakByTruncatingTail;
    [ti setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    self.quickEqBypassCheck = [NSButton checkboxWithTitle:RLPTr(@"20 段 PEQ") target:self action:@selector(onEqBypass:)];
    self.quickEqBypassCheck.identifier = @"wb.quickeq.bypass";
    self.quickEqBypassCheck.font = t.small;
    self.quickEqBypassCheck.state = NSControlStateValueOn;
    [self.quickEqBypassCheck setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.quickEqPresetPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.quickEqPresetPopup.identifier = @"wb.quickeq.preset";
    self.quickEqPresetPopup.target = self;
    self.quickEqPresetPopup.action = @selector(onEqPresetLoad:);
    self.quickEqPresetPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.quickEqPresetPopup);
    [self.quickEqPresetPopup addItemWithTitle:RLPTr(@"加载预设…")];

    self.quickEqStatusLabel = RLPLabel(RLPTr(@"PEQ 开"), t.caption, t.mut);
    self.quickEqStatusLabel.identifier = @"wb.quickeq.status";
    self.quickEqStatusLabel.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.quickEqStatusLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.quickEqOpenBtn = [NSButton buttonWithTitle:RLPTr(@"打开调音台") target:self action:@selector(onOpenEqTab:)];
    self.quickEqOpenBtn.bezelStyle = NSBezelStyleRounded;
    self.quickEqOpenBtn.identifier = @"wb.quickeq.open";
    self.quickEqOpenBtn.font = t.small;

    [inner addArrangedSubview:ti];
    [inner addArrangedSubview:self.quickEqBypassCheck];
    [inner addArrangedSubview:self.quickEqPresetPopup];
    [inner addArrangedSubview:self.quickEqStatusLabel];
    [inner addArrangedSubview:[[NSView alloc] init]];
    [inner addArrangedSubview:self.quickEqOpenBtn];
    [self addFullWidth:card toStack:self.panelAB height:0];
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"快捷 EQ");
        s.quickEqBypassCheck.title = RLPTr(@"20 段 PEQ");
        if (s.quickEqPresetPopup.numberOfItems > 0) [s.quickEqPresetPopup itemAtIndex:0].title = RLPTr(@"加载预设…");
        s.quickEqOpenBtn.title = RLPTr(@"打开调音台");
    }];
}

- (void)onOpenEqTab:(id)sender {
    (void)sender;
    [self selectStudioTab:@"eq"];
}

- (void)syncQuickEqControls {
    if (self.quickEqBypassCheck) {
        self.quickEqBypassCheck.state = self.peqBypassed ? NSControlStateValueOff : NSControlStateValueOn;
    }
    if (self.quickEqStatusLabel) {
        NSString *peqState = self.peqBypassed ? RLPTr(@"PEQ 旁路") : RLPTr(@"PEQ 开");
        NSString *extEq = [self str:@"eq" def:@""];
        if (extEq.length && ![extEq isEqualToString:@"0"]) {
            self.quickEqStatusLabel.stringValue = [NSString stringWithFormat:@"%@ · %@%@",
                peqState, RLPTr(@"外部 EQ："), extEq.lastPathComponent];
        } else {
            self.quickEqStatusLabel.stringValue = peqState;
        }
    }
}

#pragma mark - EQ 调音台页签

- (void)buildEqSection {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.eq"];
    NSStackView *inner = [[NSStackView alloc] init];
    inner.orientation = NSUserInterfaceLayoutOrientationVertical;
    inner.alignment = NSLayoutAttributeLeading;
    inner.spacing = 10;
    inner.edgeInsets = NSEdgeInsetsMake(12, 14, 14, 14);
    inner.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:inner];
    [NSLayoutConstraint activateConstraints:@[
        [inner.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [inner.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [inner.topAnchor constraintEqualToAnchor:card.topAnchor],
        [inner.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSStackView *head = [[NSStackView alloc] init];
    head.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    head.alignment = NSLayoutAttributeCenterY;
    head.spacing = 10;
    NSTextField *ti = [self sectionTitle:RLPTr(@"均衡（20 段 PEQ · 推子板 + 单段检查器 + OPRA）")];
    ti.lineBreakMode = NSLineBreakByTruncatingTail;
    [ti setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.eqExtLabel = RLPLabel(RLPTr(@"外部 EQ：未加载"), t.small, t.mut);
    self.eqExtLabel.identifier = @"wb.eq.extpath";
    self.eqExtLabel.lineBreakMode = NSLineBreakByTruncatingMiddle;
    [self.eqExtLabel setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    self.eqPresetPopup = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    self.eqPresetPopup.target = self;
    self.eqPresetPopup.action = @selector(onEqPresetLoad:);
    self.eqPresetPopup.identifier = @"wb.eqpreset";
    self.eqPresetPopup.font = t.small;
    RLPWorkbenchMakePopupTruncate(self.eqPresetPopup);
    [self.eqPresetPopup addItemWithTitle:RLPTr(@"加载预设…")];

    [head addArrangedSubview:ti];
    [head addArrangedSubview:[[NSView alloc] init]];
    [head addArrangedSubview:self.eqExtLabel];
    [head addArrangedSubview:self.eqPresetPopup];
    [inner addArrangedSubview:head];
    [head.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;

    self.eqView = [[RLPEqualizerView alloc] initWithFrame:NSMakeRect(0, 0, 900, 520)];
    self.eqView.translatesAutoresizingMaskIntoConstraints = NO;
    [self.eqView setEmbeddedInPage:YES];
    [self.eqView setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
    __weak __typeof__(self) weakSelf = self;
    self.eqView.onContentSizeChanged = ^{
        [weakSelf updateEqHeight];
    };
    self.eqHeightConstraint = [self.eqView.heightAnchor constraintEqualToConstant:MAX(360, [self.eqView preferredContentHeight])];
    self.eqHeightConstraint.active = YES;
    [inner addArrangedSubview:self.eqView];
    NSLayoutConstraint *eqW = [self.eqView.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28];
    eqW.priority = NSLayoutPriorityDefaultHigh;
    eqW.active = YES;
    [self addFullWidth:card toStack:self.panelEQ height:0];
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"均衡（20 段 PEQ · 推子板 + 单段检查器 + OPRA）");
        if (s.eqPresetPopup.numberOfItems > 0) [s.eqPresetPopup itemAtIndex:0].title = RLPTr(@"加载预设…");
    }];
}

- (void)updateEqHeight {
    if (!self.eqView || !self.eqHeightConstraint) return;
    CGFloat h = [self.eqView preferredContentHeight];
    if (h < 320.0) h = 320.0;
    self.eqHeightConstraint.constant = h;
}

#pragma mark - 音质监控页签（分析总开关 / 自动分析 / 重试 / 三摘要 + 真实 /api/status 遥测）

- (void)buildMonitorSection {
    RLPTheme *t = [RLPTheme current];
    NSView *card = [self cardWithIdentifier:@"wb.monitor"];
    NSStackView *inner = [[NSStackView alloc] init];
    inner.orientation = NSUserInterfaceLayoutOrientationVertical;
    inner.alignment = NSLayoutAttributeLeading;
    inner.spacing = 10;
    inner.detachesHiddenViews = YES;
    inner.edgeInsets = NSEdgeInsetsMake(12, 14, 14, 14);
    inner.translatesAutoresizingMaskIntoConstraints = NO;
    [card addSubview:inner];
    [NSLayoutConstraint activateConstraints:@[
        [inner.leadingAnchor constraintEqualToAnchor:card.leadingAnchor],
        [inner.trailingAnchor constraintEqualToAnchor:card.trailingAnchor],
        [inner.topAnchor constraintEqualToAnchor:card.topAnchor],
        [inner.bottomAnchor constraintEqualToAnchor:card.bottomAnchor],
    ]];

    NSTextField *ti = [self sectionTitle:RLPTr(@"音质监控")];
    NSTextField *anlNote = RLPLabel(RLPTr(@"以下指标反映音源文件，不是处理后的实时输出。"), t.small, t.mut);
    anlNote.maximumNumberOfLines = 2;
    anlNote.lineBreakMode = NSLineBreakByWordWrapping;
    [anlNote setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    // 中性说明，不是告警：它只是解释「分轨片段分析的是源文件」。
    // 用 warn 会把一句普通解释画成红色提示（与刚才修的信号链节点说明同一类错误）。
    self.monCueNote = RLPLabel(RLPTr(@"当前播放为分轨片段；音质分析针对源文件。"), t.caption, t.mut2);
    self.monCueNote.identifier = @"wb.mon.cuenote";
    self.monCueNote.hidden = YES;

    self.monMasterCheck = [NSButton checkboxWithTitle:RLPTr(@"启用音质监控") target:self action:@selector(onMonMasterChanged:)];
    self.monMasterCheck.identifier = @"wb.mon.master";
    self.monMasterCheck.font = t.small;
    self.monMasterCheck.state = self.monMasterEnabled ? NSControlStateValueOn : NSControlStateValueOff;
    self.monMasterCheck.keyEquivalent = @"";
    self.monMasterCheck.refusesFirstResponder = YES;

    self.monAutoCheck = [NSButton checkboxWithTitle:RLPTr(@"播放时自动分析") target:self action:@selector(onMonAutoChanged:)];
    self.monAutoCheck.identifier = @"wb.mon.auto";
    self.monAutoCheck.font = t.small;
    self.monAutoCheck.keyEquivalent = @"";
    self.monAutoCheck.refusesFirstResponder = YES;

    self.monRetryBtn = [NSButton buttonWithTitle:RLPTr(@"重试") target:self action:@selector(onMonRetry:)];
    self.monRetryBtn.bezelStyle = NSBezelStyleRounded;
    self.monRetryBtn.identifier = @"wb.mon.retry";
    self.monRetryBtn.font = t.small;
    self.monRetryBtn.hidden = YES;
    self.monRetryBtn.keyEquivalent = @"";
    self.monRetryBtn.refusesFirstResponder = YES;

    NSStackView *ctlRow = [[NSStackView alloc] init];
    ctlRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    ctlRow.alignment = NSLayoutAttributeCenterY;
    ctlRow.spacing = 12;
    [ctlRow addArrangedSubview:self.monMasterCheck];
    [ctlRow addArrangedSubview:self.monAutoCheck];
    [ctlRow addArrangedSubview:[[NSView alloc] init]];
    [ctlRow addArrangedSubview:self.monRetryBtn];

    self.monAnlCard = [[NSStackView alloc] init];
    self.monAnlCard.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.monAnlCard.alignment = NSLayoutAttributeLeading;
    self.monAnlCard.spacing = 6;
    self.monAnlCard.detachesHiddenViews = YES;
    self.monAnlCard.identifier = @"wb.mon.anlcard";

    NSStackView *sumRow = [[NSStackView alloc] init];
    sumRow.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    sumRow.distribution = NSStackViewDistributionFillEqually;
    sumRow.spacing = 8;

    auto MakeSumBox = ^NSTextField *(NSString *ident, NSString *rawCap) {
        NSView *box = [self cardWithIdentifier:ident];
        NSTextField *lab = RLPLabel(RLPTr(rawCap), t.caption, t.mut);
        lab.translatesAutoresizingMaskIntoConstraints = NO;
        [self.langUpdaters addObject:^{ lab.stringValue = RLPTr(rawCap); }];
        NSTextField *val = RLPLabel(RLPTr(@"未分析"), t.small, t.text);
        val.translatesAutoresizingMaskIntoConstraints = NO;
        val.lineBreakMode = NSLineBreakByTruncatingTail;
        val.maximumNumberOfLines = 2;
        [val setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
        [box addSubview:lab];
        [box addSubview:val];
        [NSLayoutConstraint activateConstraints:@[
            [box.heightAnchor constraintGreaterThanOrEqualToConstant:54],
            [lab.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:10],
            [lab.topAnchor constraintEqualToAnchor:box.topAnchor constant:8],
            [val.leadingAnchor constraintEqualToAnchor:box.leadingAnchor constant:10],
            [val.trailingAnchor constraintEqualToAnchor:box.trailingAnchor constant:-10],
            [val.topAnchor constraintEqualToAnchor:lab.bottomAnchor constant:4],
            [val.bottomAnchor constraintLessThanOrEqualToAnchor:box.bottomAnchor constant:-8],
        ]];
        [sumRow addArrangedSubview:box];
        return val;
    };
    self.monDynValue = MakeSumBox(@"wb.mon.dyn", @"动态");
    self.monQualValue = MakeSumBox(@"wb.mon.qual", @"音质");
    self.monFakeValue = MakeSumBox(@"wb.mon.fake", @"假无损");

    self.monAnlStatus = RLPLabel(@"", t.caption, t.mut);
    self.monAnlStatus.identifier = @"wb.mon.anlstatus";
    self.monAnlStatus.lineBreakMode = NSLineBreakByTruncatingTail;
    [self.monAnlStatus setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    [self.monAnlCard addArrangedSubview:sumRow];
    [self.monAnlCard addArrangedSubview:self.monAnlStatus];
    [sumRow.widthAnchor constraintEqualToAnchor:self.monAnlCard.widthAnchor].active = YES;

    NSTextField *note = RLPLabel(RLPTr(@"以下遥测仅显示后端 /api/status 实际返回字段，未播放或不可用字段显示 N/A。"), t.small, t.mut);
    note.maximumNumberOfLines = 2;
    note.lineBreakMode = NSLineBreakByWordWrapping;
    [note setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];

    [inner addArrangedSubview:ti];
    [inner addArrangedSubview:anlNote];
    [inner addArrangedSubview:self.monCueNote];
    [inner addArrangedSubview:ctlRow];
    [inner addArrangedSubview:self.monAnlCard];
    [inner addArrangedSubview:note];
    [ctlRow.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;
    [self.monAnlCard.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;

    self.monitorRowsStack = [[NSStackView alloc] init];
    self.monitorRowsStack.orientation = NSUserInterfaceLayoutOrientationVertical;
    self.monitorRowsStack.alignment = NSLayoutAttributeLeading;
    self.monitorRowsStack.spacing = 6;
    [inner addArrangedSubview:self.monitorRowsStack];
    [self.monitorRowsStack.widthAnchor constraintEqualToAnchor:inner.widthAnchor constant:-28].active = YES;

    [self addFullWidth:card toStack:self.panelMonitor height:0];
    [self refreshMonitor];
    __weak __typeof__(self) weakSelf = self;
    [self.langUpdaters addObject:^{
        __typeof__(self) s = weakSelf;
        if (!s) return;
        ti.stringValue = RLPTr(@"音质监控");
        anlNote.stringValue = RLPTr(@"以下指标反映音源文件，不是处理后的实时输出。");
        s.monCueNote.stringValue = RLPTr(@"当前播放为分轨片段；音质分析针对源文件。");
        s.monMasterCheck.title = RLPTr(@"启用音质监控");
        s.monAutoCheck.title = RLPTr(@"播放时自动分析");
        note.stringValue = RLPTr(@"以下遥测仅显示后端 /api/status 实际返回字段，未播放或不可用字段显示 N/A。");
    }];
}

- (void)onMonMasterChanged:(NSButton *)sender {
    self.monMasterEnabled = (sender.state == NSControlStateValueOn);
    [[NSUserDefaults standardUserDefaults] setBool:self.monMasterEnabled forKey:kMonMasterKey];
    if (!self.monMasterEnabled) {
        if (self.anlBusy) {
            self.anlBusy = NO;
            ++self.anlSeq;
            if ([RLPCoreClient shared].started) {
                [[RLPCoreClient shared] postJSON:@"/api/anl/cancel" body:@"" completion:nil];
            }
        }
        self.anlHealth = nil;
        self.anlError = nil;
        self.anlAutoDonePath = nil;
    }
    [self refreshMonitor];
    if (self.monMasterEnabled) [self maybeAutoAnalyzeFromStatus];
}

- (void)onMonAutoChanged:(NSButton *)sender {
    BOOL on = (sender.state == NSControlStateValueOn);
    [self postSettings:@{@"autoanl": on ? @"1" : @"0"}];
}

- (void)onMonRetry:(id)sender {
    (void)sender;
    if (!self.monMasterEnabled) return;
    NSString *path = self.anlPath.length ? self.anlPath : RLPWorkbenchStatusPath(self.status);
    if (!RLPWorkbenchIsLocalAudioPath(path)) return;
    self.anlPath = path;
    [self fetchMonitorHealthForPath:path force:YES];
}

- (void)fetchMonitorHealthForPath:(NSString *)path force:(BOOL)force {
    if (![RLPCoreClient shared].started || !RLPWorkbenchIsLocalAudioPath(path)) return;
    const NSUInteger seq = ++self.anlSeq;
    self.anlBusy = YES;
    self.anlHealth = nil;
    self.anlError = nil;
    [self refreshMonitor];
    NSString *url = [NSString stringWithFormat:@"/api/health?file=%@%@", RLPEnc(path), force ? @"&force=1" : @""];
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:url completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || seq != self_.anlSeq) return;
        self_.anlBusy = NO;
        const BOOL isCancelled = [json isKindOfClass:[NSDictionary class]] &&
            (([json[@"cancelled"] respondsToSelector:@selector(boolValue)] && [json[@"cancelled"] boolValue]) ||
             ([json[@"code"] isKindOfClass:[NSString class]] && [json[@"code"] isEqualToString:@"analysis.cancelled"]));
        if (json && [json[@"ok"] boolValue]) {
            self_.anlHealth = RLPWorkbenchUnwrapHealth(json);
            self_.anlError = nil;
        } else if (isCancelled) {
            self_.anlHealth = nil;
            self_.anlError = nil;
        } else {
            NSString *err = [json[@"error"] isKindOfClass:[NSString class]] ? json[@"error"] : RLPTr(@"分析失败");
            self_.anlError = err;
        }
        [self_ refreshMonitor];
    }];
}

- (void)maybeAutoAnalyzeFromStatus {
    if (self.viewDisappeared) return;
    NSDictionary *st = self.status ?: @{};
    NSString *path = RLPWorkbenchStatusPath(st);
    const BOOL playing = [st[@"playing"] boolValue] && ![st[@"paused"] boolValue];
    const BOOL autoOn = RLPWorkbenchAutoAnlEnabled(self.settings);
    if (RLPWorkbenchShouldAutoAnalyze(path, playing, self.monMasterEnabled, autoOn,
                                      self.anlAutoDonePath, self.anlBusy, self.anlHealth != nil)) {
        self.anlAutoDonePath = path;
        [self fetchMonitorHealthForPath:path force:NO];
    }
}

- (void)refreshMonitor {
    if (!self.monitorRowsStack) return;
    RLPTheme *t = [RLPTheme current];

    // 1) 分析总开关 / 自动分析 / 重试 / 三摘要
    NSDictionary *st = self.status ?: @{};
    NSString *path = RLPWorkbenchStatusPath(st);
    const BOOL isCue = [st[@"cueStart"] respondsToSelector:@selector(doubleValue)] && [st[@"cueStart"] doubleValue] >= 0.0;
    const BOOL autoOn = RLPWorkbenchAutoAnlEnabled(self.settings);
    const BOOL isLocal = RLPWorkbenchIsLocalAudioPath(path);

    if (self.monCueNote) self.monCueNote.hidden = !isCue;
    if (self.monMasterCheck) self.monMasterCheck.state = self.monMasterEnabled ? NSControlStateValueOn : NSControlStateValueOff;
    if (self.monAutoCheck) {
        self.monAutoCheck.state = autoOn ? NSControlStateValueOn : NSControlStateValueOff;
        self.monAutoCheck.enabled = self.monMasterEnabled;
    }
    if (self.monRetryBtn) {
        self.monRetryBtn.hidden = !self.monMasterEnabled || !isLocal || (!self.anlError.length && self.anlHealth != nil);
        self.monRetryBtn.enabled = self.monMasterEnabled && isLocal && !self.anlBusy;
        self.monRetryBtn.title = self.anlError.length ? RLPTr(@"重试") : RLPTr(@"立即分析");
    }
    if (self.monAnlCard) {
        self.monAnlCard.hidden = !self.monMasterEnabled;
    }
    if (self.monMasterEnabled && self.monDynValue && self.monQualValue && self.monFakeValue) {
        if (self.anlHealth) {
            NSDictionary<NSString *, NSString *> *sums = RLPWorkbenchAnalysisSummaries(self.anlHealth);
            self.monDynValue.stringValue = sums[@"dyn"] ?: RLPTr(@"未分析");
            self.monQualValue.stringValue = sums[@"qual"] ?: RLPTr(@"未分析");
            self.monFakeValue.stringValue = sums[@"fake"] ?: RLPTr(@"未分析");
            self.monDynValue.textColor = t.text;
            self.monQualValue.textColor = t.text;
            self.monFakeValue.textColor = t.text;
            if ([sums[@"incomplete"] isEqualToString:@"1"]) {
                self.monAnlStatus.stringValue = RLPTr(@"文件可能不完整");
                self.monAnlStatus.textColor = t.warn;
            } else {
                self.monAnlStatus.stringValue = @"";
            }
        } else {
            NSString *stateStr = self.anlBusy ? RLPTr(@"分析中…")
                               : (self.anlError.length ? RLPTr(@"分析失败")
                               : (!path.length ? RLPTr(@"等待播放")
                               : (!isLocal ? RLPTr(@"仅本地文件可分析")
                               : (autoOn ? RLPTr(@"等待分析") : RLPTr(@"未分析")))));
            self.monDynValue.stringValue = stateStr;
            self.monQualValue.stringValue = stateStr;
            self.monFakeValue.stringValue = stateStr;
            self.monDynValue.textColor = self.anlError.length ? t.warn : t.mut;
            self.monQualValue.textColor = self.anlError.length ? t.warn : t.mut;
            self.monFakeValue.textColor = self.anlError.length ? t.warn : t.mut;
            self.monAnlStatus.stringValue = self.anlError.length
                ? [NSString stringWithFormat:@"%@%@", RLPTr(@"分析失败："), self.anlError]
                : @"";
            self.monAnlStatus.textColor = self.anlError.length ? t.warn : t.mut;
        }
    }

    // 2) /api/status 遥测行
    NSArray<NSDictionary<NSString *, NSString *> *> *rows = RLPWorkbenchMonitorRows(self.status);
    if (self.monitorValueLabels.count == 0) {
        NSString *lastGrp = nil;
        for (NSDictionary<NSString *, NSString *> *r in rows) {
            NSString *grp = r[@"group"] ?: @"";
            if (![grp isEqualToString:lastGrp]) {
                lastGrp = grp;
                NSTextField *gh = RLPLabel(grp, [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold], t.accentText);
                [self.monitorRowsStack addArrangedSubview:gh];
            }
            NSStackView *line = [[NSStackView alloc] init];
            line.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            line.alignment = NSLayoutAttributeCenterY;
            line.spacing = 8;
            NSTextField *lab = RLPLabel(r[@"label"] ?: @"", t.small, t.mut);
            [lab.widthAnchor constraintEqualToConstant:150].active = YES;
            NSTextField *val = RLPLabel(r[@"value"] ?: @"N/A", t.mono, t.text);
            val.identifier = [NSString stringWithFormat:@"wb.mon.%@", r[@"key"] ?: @""];
            val.lineBreakMode = NSLineBreakByTruncatingTail;
            val.toolTip = val.stringValue;
            // Compress diagnostics before breaking the document width constraint.
            [val setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
            [line addArrangedSubview:lab];
            [line addArrangedSubview:val];
            self.monitorValueLabels[r[@"key"] ?: @""] = val;
            [self.monitorRowsStack addArrangedSubview:line];
            [line.widthAnchor constraintLessThanOrEqualToAnchor:self.monitorRowsStack.widthAnchor].active = YES;
        }
    } else {
        for (NSDictionary<NSString *, NSString *> *r in rows) {
            NSTextField *val = self.monitorValueLabels[r[@"key"] ?: @""];
            if (val) {
                NSString *v = r[@"value"] ?: @"N/A";
                val.stringValue = v;
                val.toolTip = v;
                val.textColor = [v isEqualToString:@"N/A"] ? t.mut : t.text;
            }
        }
    }
}

#pragma mark - 滤波 / 相位 / 覆盖控制

- (void)onPcmSlotChanged:(NSSegmentedControl *)sender {
    self.editingNxFilter = (sender.selectedSegment == 1);
    [self rebuildFilterControls];
}

- (void)onPcmAdvToggle:(id)sender {
    (void)sender;
    self.pcmAdvExpanded = !self.pcmAdvExpanded;
    self.pcmAdvBox.hidden = !self.pcmAdvExpanded;
    self.pcmAdvToggle.title = self.pcmAdvExpanded ? RLPTr(@"高级 ▾") : RLPTr(@"高级 ▸");
}

- (void)onDsdAdvToggle:(id)sender {
    (void)sender;
    self.dsdAdvExpanded = !self.dsdAdvExpanded;
    self.dsdAdvBox.hidden = !self.dsdAdvExpanded;
    self.dsdAdvToggle.title = self.dsdAdvExpanded ? RLPTr(@"高级 ▾") : RLPTr(@"高级 ▸");
}

- (void)onMoreToggle:(id)sender {
    (void)sender;
    self.outputAdvExpanded = !self.outputAdvExpanded;
    self.outputAdvBox.hidden = !self.outputAdvExpanded;
    self.moreToggle.title = self.outputAdvExpanded ? RLPTr(@"高级 ▾") : RLPTr(@"高级 ▸");
}

- (void)onFilterResetOverride:(id)sender {
    (void)sender;
    [self postSettings:RLPWorkbenchClearFilterOverridePayload()];
}

- (void)rebuildFilterControls {
    RLPTheme *t = [RLPTheme current];
    for (NSStackView *row in @[self.filterQuickRow1 ?: [NSStackView new], self.filterQuickRow2 ?: [NSStackView new]]) {
        for (NSView *v in [row.arrangedSubviews copy]) {
            [row removeArrangedSubview:v];
            [v removeFromSuperview];
        }
    }
    if (self.filterQuickRow2) self.filterQuickRow2.hidden = YES;
    BOOL slotIsNx = self.editingNxFilter;
    NSString *cur = RLPWorkbenchEditingFilter(self.settings, self.editingNxFilter, &slotIsNx);
    self.editingNxFilter = slotIsNx;
    if (self.pcmSlotSeg) self.pcmSlotSeg.selectedSegment = slotIsNx ? 1 : 0;

    NSString *f1 = [self str:@"filter" def:@""];
    NSString *fnx = [self str:@"filterNx" def:@""];
    self.pcmSlotsSummary.stringValue = [NSString stringWithFormat:@"1x: %@ · Nx: %@",
        f1.length ? f1 : RLPTr(@"自动"), fnx.length ? fnx : RLPTr(@"跟随 1x")];

    NSArray<NSDictionary *> *pool = self.filters;
    if (self.filterQuery.length) {
        NSString *q = self.filterQuery.lowercaseString;
        NSMutableArray *hit = [NSMutableArray array];
        for (NSDictionary *it in self.filters) {
            NSString *n = [it[@"name"] isKindOfClass:[NSString class]] ? it[@"name"] : @"";
            if ([n.lowercaseString rangeOfString:q].location != NSNotFound) [hit addObject:it];
        }
        pool = hit;
    }
    NSArray<NSDictionary *> *groups = RLPFilterGroups(pool);
    [self.filterAll removeAllItems];
    // 允许自动（空值）选项
    if (!self.filterQuery.length) {
        [self.filterAll addItemWithTitle:RLPTr(@"自动（推荐）")];
        [[self.filterAll lastItem] setRepresentedObject:@{@"name": @"", @"nx": @(slotIsNx)}];
    }
    NSInteger quick = 0;
    for (NSDictionary *g in groups) {
        NSInteger perGroup = 0;
        NSString *gname = g[@"group"];
        NSMenuItem *header = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"— %@ —", gname] action:nil keyEquivalent:@""];
        header.enabled = NO;
        [[self.filterAll menu] addItem:header];
        for (NSDictionary *it in g[@"items"]) {
            NSString *n = it[@"name"];
            NSInteger tpi = [it[@"tapsPerInput"] respondsToSelector:@selector(integerValue)] ? [it[@"tapsPerInput"] integerValue] : 0;
            BOOL is2s = [it[@"twoStage"] respondsToSelector:@selector(boolValue)] && [it[@"twoStage"] boolValue];
            id nomTaps = it[@"nominalTaps"] ?: (it[@"taps"] ?: @0);
            NSString *tapDesc = tpi > 0
                ? [NSString stringWithFormat:@"%ld/输入 · 标称 %@ taps", (long)tpi, nomTaps]
                : [NSString stringWithFormat:@"标称 %@ taps", nomTaps];
            NSString *stageTag = is2s ? @" · 两段式" : @"";
            NSString *label = [NSString stringWithFormat:@"%@  ·  %@%@  ·  %@", n, it[@"phaseName"] ?: @"", stageTag, tapDesc];
            [self.filterAll addItemWithTitle:label];
            [[self.filterAll lastItem] setRepresentedObject:@{@"name": n, @"nx": @(RLPWorkbenchFilterUsesNx(it))}];
            if (perGroup < 2 && quick < 6 && !self.filterQuery.length) {
                NSButton *b = [NSButton buttonWithTitle:n target:self action:@selector(onFilterQuick:)];
                b.bezelStyle = NSBezelStyleRounded;
                b.identifier = n;
                b.lineBreakMode = NSLineBreakByTruncatingMiddle;
                b.contentTintColor = [n isEqualToString:cur] ? t.accentText : t.text;
                b.font = [NSFont systemFontOfSize:10 weight:[n isEqualToString:cur] ? NSFontWeightBold : NSFontWeightRegular];
                [b setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow forOrientation:NSLayoutConstraintOrientationHorizontal];
                NSStackView *targetRow = (quick < 3) ? self.filterQuickRow1 : self.filterQuickRow2;
                [targetRow addArrangedSubview:b];
                if (quick >= 3 && self.filterQuickRow2) self.filterQuickRow2.hidden = NO;
                ++quick; ++perGroup;
            }
        }
    }
    for (NSInteger i = 0; i < (NSInteger)self.filterAll.numberOfItems; ++i) {
        NSDictionary *ro = [[self.filterAll itemAtIndex:i] representedObject];
        if ([ro isKindOfClass:[NSDictionary class]] && [ro[@"name"] isEqualToString:cur]) {
            [self.filterAll selectItemAtIndex:i];
            break;
        }
    }
    // 同步 SDM 1x/Nx 滤波下拉
    auto FillSdmPopup = ^(NSPopUpButton *pop, NSString *defTitle, NSString *curVal) {
        if (!pop) return;
        [pop removeAllItems];
        [pop addItemWithTitle:defTitle];
        [[pop lastItem] setRepresentedObject:@""];
        for (NSDictionary *it in self.filters) {
            NSString *n = it[@"name"];
            if (![n isKindOfClass:[NSString class]] || !n.length) continue;
            [pop addItemWithTitle:n];
            [[pop lastItem] setRepresentedObject:n];
        }
        NSInteger sel = 0;
        for (NSInteger i = 0; i < (NSInteger)pop.numberOfItems; ++i) {
            if ([[[pop itemAtIndex:i] representedObject] isEqualToString:curVal ?: @""]) { sel = i; break; }
        }
        [pop selectItemAtIndex:sel];
    };
    FillSdmPopup(self.sdmFilt1Popup, RLPTr(@"跟随 PCM 1x"), [self str:@"sdmfilt" def:@""]);
    FillSdmPopup(self.sdmFiltNxPopup, RLPTr(@"跟随 PCM Nx"), [self str:@"sdmfiltnx" def:@""]);

    // 手动覆盖状态与恢复按钮
    BOOL hasOv = RLPWorkbenchHasFilterOverride(self.settings);
    NSString *ovSum = RLPWorkbenchFilterOverrideSummary(self.settings);
    self.filterOverrideLabel.stringValue = hasOv
        ? [NSString stringWithFormat:@"%@：%@", RLPTr(@"已手动覆盖"), ovSum]
        : RLPTr(@"跟随滤波器预设");
    self.filterOverrideLabel.textColor = hasOv ? t.warn : t.mut;
    self.filterResetButton.enabled = hasOv;

    [self syncPhaseSeg];
}

- (void)syncPhaseSeg {
    BOOL slotIsNx = self.editingNxFilter;
    NSString *cur = RLPWorkbenchEditingFilter(self.settings, self.editingNxFilter, &slotIsNx);
    self.editingNxFilter = slotIsNx;
    NSArray *phases = @[@"linear", @"minimum", @"intermediate"];
    NSString *curPhase = nil;
    for (NSDictionary *it in self.filters)
        if ([it[@"name"] isEqualToString:cur]) curPhase = it[@"phase"];
    for (NSInteger i = 0; i < (NSInteger)phases.count; ++i) {
        NSString *target = RLPFilterWithPhase(cur, phases[i], self.filters);
        const BOOL avail = (target.length > 0) || [phases[i] isEqualToString:curPhase ?: @""];
        [self.phaseSeg setEnabled:avail forSegment:i];
    }
    NSInteger idx = curPhase ? [phases indexOfObject:curPhase] : NSNotFound;
    if (idx != NSNotFound) self.phaseSeg.selectedSegment = idx;
}

- (void)onPhaseChanged:(NSSegmentedControl *)sender {
    NSArray *phases = @[@"linear", @"minimum", @"intermediate"];
    const NSInteger i = sender.selectedSegment;
    if (i < 0 || i >= (NSInteger)phases.count) return;
    BOOL slotIsNx = self.editingNxFilter;
    NSString *cur = RLPWorkbenchEditingFilter(self.settings, self.editingNxFilter, &slotIsNx);
    self.editingNxFilter = slotIsNx;
    NSString *target = RLPFilterWithPhase(cur, phases[i], self.filters);
    if (!target.length) { RLPToast(RLPTr(@"当前滤波的同家族没有这个相位")); [self syncPhaseSeg]; return; }
    if ([target isEqualToString:cur]) return;
    [self postSettings:@{(slotIsNx ? @"filterNx" : @"filter"): target}];
}

- (void)showFilterDetails:(NSButton *)sender {
    [self.filterDetailPopover close];
    RLPTheme *theme = [RLPTheme current];
    NSStackView *card = [[NSStackView alloc] init];
    card.orientation = NSUserInterfaceLayoutOrientationVertical;
    card.alignment = NSLayoutAttributeLeading;
    card.spacing = 7;
    NSPopUpButton *list = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    list.target = self;
    list.action = @selector(selectFilterDetail:);
    list.identifier = @"wb.filter.details.preset";
    for (NSDictionary *group in RLPFilterGroups(self.filters)) {
        NSMenuItem *heading = [[NSMenuItem alloc] initWithTitle:group[@"group"] action:nil keyEquivalent:@""];
        heading.enabled = NO;
        [list.menu addItem:heading];
        for (NSDictionary *preset in group[@"items"]) {
            NSString *name = preset[@"name"];
            if (![name isKindOfClass:[NSString class]] || [name isEqualToString:@"auto"]) continue;
            [list addItemWithTitle:name];
            list.lastItem.representedObject = name;
        }
    }
    NSString *current = RLPWorkbenchEditingFilter(self.settings, self.editingNxFilter, NULL);
    if (current.length) [list selectItemWithTitle:current];
    if (![list.selectedItem.representedObject isKindOfClass:[NSString class]]) {
        for (NSMenuItem *item in list.itemArray) {
            if ([item.representedObject isKindOfClass:[NSString class]]) { [list selectItem:item]; break; }
        }
    }
    [card addArrangedSubview:list];

    self.filterDetailSummary = RLPLabel(@"", theme.small, theme.text2);
    self.filterDetailSummary.maximumNumberOfLines = 4;
    self.filterDetailSummary.lineBreakMode = NSLineBreakByWordWrapping;
    [card addArrangedSubview:self.filterDetailSummary];
    [self.filterDetailSummary.widthAnchor constraintEqualToAnchor:card.widthAnchor].active = YES;

    NSArray<NSString *> *titles = @[RLPTr(@"频率响应（Hz / dB）"), RLPTr(@"通带（Hz / dB）"),
        RLPTr(@"群延迟（Hz / ms）"), RLPTr(@"冲激响应（ms / 相对振幅）")];
    NSMutableArray<RLPFilterDetailPlot *> *plots = [NSMutableArray arrayWithCapacity:titles.count];
    for (NSUInteger i = 0; i < titles.count; i += 2) {
        NSStackView *row = [[NSStackView alloc] init];
        row.distribution = NSStackViewDistributionFillEqually;
        row.spacing = 10;
        [card addArrangedSubview:row];
        [row.widthAnchor constraintEqualToAnchor:card.widthAnchor].active = YES;
        for (NSUInteger j = i; j < i + 2; ++j) {
            NSStackView *column = [[NSStackView alloc] init];
            column.orientation = NSUserInterfaceLayoutOrientationVertical;
            column.alignment = NSLayoutAttributeLeading;
            column.spacing = 0;
            [row addArrangedSubview:column];
            [column addArrangedSubview:RLPLabel(titles[j], theme.small, theme.text)];
            RLPFilterDetailPlot *plot = [[RLPFilterDetailPlot alloc] init];
            [column addArrangedSubview:plot];
            [plot.widthAnchor constraintEqualToAnchor:column.widthAnchor].active = YES;
            [plot.heightAnchor constraintEqualToConstant:94].active = YES;
            [plots addObject:plot];
        }
    }
    self.filterDetailPlots = plots;
    self.filterDetailPopover = RLPShowCardPopover(sender, RLPCardController(card, 560, 326), 560);
    [self selectFilterDetail:list];
}

- (void)selectFilterDetail:(NSPopUpButton *)sender {
    NSString *name = sender.selectedItem.representedObject;
    const NSUInteger sequence = ++self.filterDetailSequence;
    self.filterDetailSummary.stringValue = RLPTr(@"读取滤波器参考数据…");
    for (RLPFilterDetailPlot *plot in self.filterDetailPlots) {
        plot.series = @[];
        plot.needsDisplay = YES;
    }
    if (![name isKindOfClass:[NSString class]]) {
        self.filterDetailSummary.stringValue = RLPTr(@"滤波器参考数据不可用");
        return;
    }
    __weak __typeof__(self) weakSelf = self;
    NSString *path = [NSString stringWithFormat:@"/api/filter/detail?name=%@", RLPEnc(name)];
    [[RLPCoreClient shared] getJSON:path completion:^(NSDictionary *json) {
        __typeof__(self) s = weakSelf;
        if (!s || sequence != s.filterDetailSequence || !s.filterDetailPopover.shown) return;
        if (![json[@"ok"] boolValue]) {
            s.filterDetailSummary.stringValue = RLPTr(@"滤波器参考数据不可用");
            return;
        }
        NSString *spec = [NSString stringWithFormat:
            RLPTr(@"参考 %@ → %@ Hz · %@"), json[@"inRate"], json[@"outRate"],
            [NSString stringWithFormat:RLPTr(@"%@ 抽头 / %@ 级"), json[@"taps"], json[@"stages"]]];
        NSString *metrics = [NSString stringWithFormat:RLPTr(@"通带纹波 %.4g dB · 阻带峰值 %.1f dB（网格 %.2f Hz）"),
            [json[@"passRippleDb"] doubleValue], [json[@"stopPeakDb"] doubleValue], [json[@"gridHz"] doubleValue]];
        NSString *ringing = [NSString stringWithFormat:RLPTr(@"−60 dB 振铃：峰前 %.3g ms / 峰后 %.3g ms"),
            [json[@"preMs"] doubleValue], [json[@"postMs"] doubleValue]];
        s.filterDetailSummary.stringValue = [@[spec, metrics, ringing] componentsJoinedByString:@"\n"];
        NSArray<NSString *> *keys = @[@"response", @"passband", @"delay", @"impulse"];
        for (NSUInteger i = 0; i < keys.count; ++i) {
            s.filterDetailPlots[i].series = json[keys[i]];
            s.filterDetailPlots[i].needsDisplay = YES;
        }
    }];
}

- (void)onFilterSearch:(NSSearchField *)sender {
    self.filterQuery = sender.stringValue;
    [self rebuildFilterControls];
}

- (void)onFilterQuick:(NSButton *)sender {
    NSString *name = sender.identifier;
    BOOL nx = NO;
    for (NSDictionary *it in self.filters) if ([it[@"name"] isEqualToString:name]) nx = RLPWorkbenchFilterUsesNx(it);
    self.editingNxFilter = nx;
    [self postSettings:@{(nx ? @"filterNx" : @"filter"): name}];
}

- (void)onFilterAllChanged:(NSPopUpButton *)sender {
    NSDictionary *ro = sender.selectedItem.representedObject;
    if (![ro isKindOfClass:[NSDictionary class]]) return;
    NSString *name = ro[@"name"] ?: @"";
    const BOOL nx = [ro[@"nx"] boolValue];
    self.editingNxFilter = nx;
    [self postSettings:@{(nx ? @"filterNx" : @"filter"): name}];
}

#pragma mark - 机架各参数 Action

- (void)onPhaseOverrideChanged:(NSPopUpButton *)sender {
    NSString *v = sender.selectedItem.representedObject;
    if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"phase": v}];
}
- (void)onTapsChanged:(NSPopUpButton *)sender {
    NSArray *vals = @[@"0", @"4095", @"32767", @"262143", @"1048575"];
    const NSInteger i = sender.indexOfSelectedItem;
    if (i >= 0 && i < (NSInteger)vals.count) [self postSettings:@{@"taps": vals[i]}];
}
- (void)onAttenChanged:(NSPopUpButton *)sender {
    NSArray *vals = @[@"0", @"120", @"160", @"180", @"220"];
    const NSInteger i = sender.indexOfSelectedItem;
    if (i >= 0 && i < (NSInteger)vals.count) [self postSettings:@{@"atten": vals[i]}];
}
- (void)onTransitionChanged:(NSPopUpButton *)sender {
    NSArray *vals = @[@"0", @"0.02", @"0.04", @"0.08", @"0.15"];
    const NSInteger i = sender.indexOfSelectedItem;
    if (i >= 0 && i < (NSInteger)vals.count) [self postSettings:@{@"transition": vals[i]}];
}
- (void)onTwoStageChanged:(NSButton *)s {
    [self postSettings:@{@"twostage": s.state == NSControlStateValueOn ? @"1" : @"0"}];
}
- (void)onIspChanged:(NSButton *)s {
    [self postSettings:@{@"isp": s.state == NSControlStateValueOn ? @"1" : @"0"}];
}
- (void)onShaperChanged:(NSPopUpButton *)sender {
    [self postSettings:@{@"shaper": sender.titleOfSelectedItem ?: @"auto"}];
}
- (void)onSdmFilt1Changed:(NSPopUpButton *)sender {
    NSString *v = sender.selectedItem.representedObject;
    if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"sdmfilt": v}];
}
- (void)onSdmFiltNxChanged:(NSPopUpButton *)sender {
    NSString *v = sender.selectedItem.representedObject;
    if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"sdmfiltnx": v}];
}
- (void)onModFamilyChanged:(NSPopUpButton *)sender {
    [self postSettings:@{@"modfamily": sender.titleOfSelectedItem ?: @"ec"}];
}
- (void)onModOrderChanged:(NSPopUpButton *)sender {
    [self postSettings:@{@"modorder": sender.titleOfSelectedItem ?: @"7"}];
}
- (void)onDirectSdmChanged:(NSButton *)s {
    [self postSettings:@{@"directsdm": s.state == NSControlStateValueOn ? @"1" : @"0"}];
}
- (void)onModCutChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"modcut": sender.titleOfSelectedItem}];
}
- (void)onAhmBitsChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"ahmbits": sender.titleOfSelectedItem}];
}
- (void)onDsdKindChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"dsdkind": sender.titleOfSelectedItem}];
}
- (void)onDsdConvChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"dsdconv": sender.titleOfSelectedItem}];
}
- (void)onDsd2StageChanged:(NSButton *)s {
    [self postSettings:@{@"dsd2stage": s.state == NSControlStateValueOn ? @"1" : @"0"}];
}
- (void)onRateChanged:(NSPopUpButton *)sender {
    NSString *v = sender.selectedItem.representedObject;
    if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"rate": v}];
}
- (void)onRateFamilyChanged:(NSPopUpButton *)sender {
    NSString *v = sender.selectedItem.representedObject;
    if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"rateFamilyPolicy": v}];
}
- (void)onDsdChanged:(NSSegmentedControl *)sender {
    NSArray *vals = @[@"0", @"64", @"128", @"256", @"512"];
    const NSInteger i = sender.selectedSegment;
    if (i >= 0 && i < (NSInteger)vals.count) [self postSettings:@{@"dsd": vals[i], @"dsdnative": @"0"}];
}
- (void)onRefreshDevicesClicked:(id)sender {
    (void)sender;
    if ([self isUpnpBackend]) {
        [self reloadUpnpDevicesForce:YES];
    } else {
        [self reloadDevices];
    }
}
- (void)onRefreshUpnpDevicesClicked:(id)sender {
    (void)sender;
    [self reloadUpnpDevicesForce:YES];
}

- (void)selectUpnpDeviceFromPopup:(NSPopUpButton *)sender {
    if (!sender || sender.indexOfSelectedItem < 0) return;
    id ro = sender.selectedItem.representedObject;
    NSString *devId = @"";
    if ([ro isKindOfClass:[NSDictionary class]] && [ro[@"id"] isKindOfClass:[NSString class]]) {
        devId = ro[@"id"];
    } else if ([ro isKindOfClass:[NSString class]]) {
        devId = (NSString *)ro;
    }

    for (NSPopUpButton *pop in @[self.topDevicePopup ?: [NSPopUpButton new], self.upnpDevicePopup ?: [NSPopUpButton new]]) {
        if (pop == self.topDevicePopup && ![self isUpnpBackend]) continue;
        for (NSInteger i = 0; i < (NSInteger)pop.numberOfItems; ++i) {
            id itemRo = [pop itemAtIndex:i].representedObject;
            NSString *rid = ([itemRo isKindOfClass:[NSDictionary class]] && [itemRo[@"id"] isKindOfClass:[NSString class]])
                ? itemRo[@"id"]
                : ([itemRo isKindOfClass:[NSString class]] ? (NSString *)itemRo : @"");
            if ([rid isEqualToString:devId]) {
                [pop selectItemAtIndex:i];
                break;
            }
        }
        pop.toolTip = pop.titleOfSelectedItem.length ? pop.titleOfSelectedItem : RLPTr(@"目标渲染器");
    }

    const NSUInteger writeSeq = ++self.upnpWriteSeq;
    ++self.settingsSeq;
    self.statusMessage.stringValue = RLPTr(@"应用中…");
    NSString *body = [NSString stringWithFormat:@"upnpdev=%@", RLPEnc(devId)];
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:@"/api/settings" body:body
        completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || writeSeq != self_.upnpWriteSeq) return;
        if (json && [json[@"ok"] boolValue]) {
            NSMutableDictionary *nextSettings = self_.settings ? [self_.settings mutableCopy] : [NSMutableDictionary dictionary];
            if ([json[@"kv"] isKindOfClass:[NSDictionary class]]) {
                [nextSettings addEntriesFromDictionary:(NSDictionary *)json[@"kv"]];
            }
            nextSettings[@"upnpdev"] = devId;
            self_.settings = nextSettings;
            self_.statusMessage.stringValue = RLPTr(@"已生效");
            RLPToast(RLPTr(@"输出设备已选择，下次播放生效"));
            [self_ syncAllControlsFromSettings];
            [self_ reloadRates];
            [self_ reloadSettings];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
        } else {
            NSString *err = ([json isKindOfClass:[NSDictionary class]] &&
                             [json[@"error"] isKindOfClass:[NSString class]] &&
                             ((NSString *)json[@"error"]).length)
                ? json[@"error"] : RLPTr(@"保存失败，已保留原值");
            self_.statusMessage.stringValue = RLPTr(@"保存失败，已保留原值");
            RLPToast(err);
            [self_ syncAllControlsFromSettings];
        }
    }];
}

- (void)onDeviceChanged:(NSPopUpButton *)sender {
    if (!sender || sender.indexOfSelectedItem < 0) return;
    if (sender == self.upnpDevicePopup || (sender == self.topDevicePopup && [self isUpnpBackend])) {
        [self selectUpnpDeviceFromPopup:sender];
        return;
    }
    NSDictionary *d = sender.selectedItem.representedObject;
    NSString *devId = ([d isKindOfClass:[NSDictionary class]] && [d[@"id"] isKindOfClass:[NSString class]])
        ? d[@"id"] : @"";
    // 在途期间先保持顶部与输出规格卡两处下拉选择一致；真实 settings 与顶部设备摘要仅在 POST 成功后更新
    const NSInteger idx = sender.indexOfSelectedItem;
    for (NSPopUpButton *pop in [self devicePopups]) {
        if (pop == self.topDevicePopup && [self isUpnpBackend]) continue;
        if (pop != sender && idx >= 0 && idx < (NSInteger)pop.numberOfItems) {
            [pop selectItemAtIndex:idx];
        }
        pop.toolTip = pop.titleOfSelectedItem.length ? pop.titleOfSelectedItem : RLPTr(@"输出设备");
    }

    const NSUInteger writeSeq = ++self.deviceWriteSeq;
    ++self.settingsSeq; // 使更早发出的 GET /api/settings 失效
    self.statusMessage.stringValue = RLPTr(@"应用中…");
    NSString *body = [NSString stringWithFormat:@"device=%@", RLPEnc(devId)];
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:@"/api/settings" body:body
        completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || writeSeq != self_.deviceWriteSeq) return;
        if (json && [json[@"ok"] boolValue]) {
            NSMutableDictionary *nextSettings = self_.settings ? [self_.settings mutableCopy] : [NSMutableDictionary dictionary];
            if ([json[@"kv"] isKindOfClass:[NSDictionary class]]) {
                [nextSettings addEntriesFromDictionary:(NSDictionary *)json[@"kv"]];
            }
            nextSettings[@"device"] = devId;
            self_.settings = nextSettings;
            self_.statusMessage.stringValue = RLPTr(@"已生效");
            NSString *transport = ([d isKindOfClass:[NSDictionary class]] && [d[@"transport"] isKindOfClass:[NSString class]])
                ? d[@"transport"] : @"";
            if ([transport isEqualToString:@"airplay"]) {
                RLPToast(RLPTr(@"AirPlay 设备：将使用系统共享输出（不独占/Hog），端到端 bit-perfect 未获验证"));
            } else {
                RLPToast(RLPTr(@"输出设备已选择，下次播放生效"));
            }
            [self_ syncAllControlsFromSettings];
            [self_ reloadRates];
            [self_ reloadSettings];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
        } else {
            NSString *err = ([json isKindOfClass:[NSDictionary class]] &&
                             [json[@"error"] isKindOfClass:[NSString class]] &&
                             ((NSString *)json[@"error"]).length)
                ? json[@"error"] : RLPTr(@"保存失败，已保留原值");
            self_.statusMessage.stringValue = RLPTr(@"保存失败，已保留原值");
            RLPToast(err);
            [self_ syncAllControlsFromSettings];
        }
    }];
}
- (void)switchBackendTo:(NSString *)bk {
    if (!bk.length) return;
    self.pendingBackend = bk;
    [self syncOutputControls];
    [self refreshTrackCard];
    [self refreshChain];
    if ([bk isEqualToString:@"upnp"] && !self.upnpDevicesLoaded && !self.upnpDiscovering && [RLPCoreClient shared].started) {
        [self reloadUpnpDevicesForce:YES];
    }
    [self postSettings:@{@"backend": bk}];
}
- (void)onTopBackendChanged:(NSSegmentedControl *)sender {
    NSArray *vals = @[@"coreaudio", @"coreaudio-shared", @"upnp"];
    const NSInteger i = sender.selectedSegment;
    if (i >= 0 && i < (NSInteger)vals.count) [self switchBackendTo:vals[i]];
}
- (void)onBackendChanged:(NSPopUpButton *)sender {
    NSArray *vals = @[@"coreaudio", @"coreaudio-shared", @"upnp"];
    const NSInteger i = sender.indexOfSelectedItem;
    if (i >= 0 && i < (NSInteger)vals.count) [self switchBackendTo:vals[i]];
}
- (void)onHogChanged:(NSButton *)sender {
    const NSControlStateValue st = sender.state;
    if (self.hogCheck && self.hogCheck != sender) self.hogCheck.state = st;
    if (self.topHogCheck && self.topHogCheck != sender) self.topHogCheck.state = st;
    [self postSettings:@{@"hogexcl": (st == NSControlStateValueOn ? @"1" : @"0")}];
}
- (void)onBitsChanged:(NSPopUpButton *)sender {
    NSArray *vals = @[@"-1", @"16", @"24", @"32"];
    const NSInteger i = sender.indexOfSelectedItem;
    if (i >= 0 && i < (NSInteger)vals.count) [self postSettings:@{@"bits": vals[i]}];
}
- (void)onBufferChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"buffer": sender.titleOfSelectedItem}];
}
- (void)onChannelsChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"channels": sender.titleOfSelectedItem}];
}
- (void)onRgModeChanged:(NSPopUpButton *)sender {
    if (sender.titleOfSelectedItem.length) [self postSettings:@{@"rgmode": sender.titleOfSelectedItem}];
}
- (void)onLoudnessChanged:(NSButton *)s {
    [self postSettings:@{@"loudness": s.state == NSControlStateValueOn ? @"1" : @"0"}];
}
- (void)onIrGpuChanged:(NSButton *)s {
    [self postSettings:@{@"irgpu": s.state == NSControlStateValueOn ? @"1" : @"0"}];
}

- (void)onPresetApply:(NSButton *)sender {
    NSString *path = [NSString stringWithFormat:@"/api/preset/apply?profile=%@", RLPEnc(sender.identifier)];
    self.statusMessage.stringValue = RLPTr(@"应用中…");
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:path body:nil completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (json && [json[@"ok"] boolValue]) {
            NSArray *notes = [json[@"notes"] isKindOfClass:[NSArray class]] ? json[@"notes"] : @[];
            NSString *saved = RLPTr(@"已保存设置，将在下一首或重新播放时生效");
            self_.bpLine.stringValue = notes.count ? [NSString stringWithFormat:@"%@ · %@", saved, [notes componentsJoinedByString:@"；"]] : saved;
            self_.statusMessage.stringValue = saved;
            RLPToast(saved);
            [self_ reloadSettings];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
        } else {
            NSString *err = [json[@"error"] isKindOfClass:[NSString class]] ? json[@"error"] : RLPTr(@"应用失败");
            self_.statusMessage.stringValue = err;
            RLPToast(err);
            [self_ syncAllControlsFromSettings];
        }
    }];
}

#pragma mark - EQ 动作

- (void)reloadEqPresets {
    const NSUInteger readSeq = ++self.peqReadSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/peq" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || readSeq != self_.peqReadSeq || self_.peqWriteInFlight > 0) return;
        if (![json isKindOfClass:[NSDictionary class]] || ![json[@"ok"] boolValue]) return;
        if (json[@"bypass"] != nil && [json[@"bypass"] respondsToSelector:@selector(boolValue)]) {
            self_.peqBypassed = [json[@"bypass"] boolValue];
        }
        if ([json[@"presets"] isKindOfClass:[NSArray class]]) {
            NSArray *names = json[@"presets"];
            self_.eqPresetNames = names;
            for (NSPopUpButton *pop in @[self_.eqPresetPopup ?: [NSPopUpButton new], self_.quickEqPresetPopup ?: [NSPopUpButton new]]) {
                [pop removeAllItems];
                [pop addItemWithTitle:RLPTr(@"加载预设…")];
                for (id name in names) if ([name isKindOfClass:[NSString class]]) [pop addItemWithTitle:name];
                // Saved names may match the command label. An empty name is reserved by the API.
                [pop insertItemWithTitle:@"" atIndex:1];
                NSMenuItem *unload = [pop itemAtIndex:1];
                unload.title = RLPTr(@"不载入（关闭均衡）");
                unload.tag = -1;
                [pop selectItemAtIndex:0];
            }
        }
        [self_ syncQuickEqControls];
        [self_ refreshChain];
    }];
}

- (void)onEqPresetLoad:(NSPopUpButton *)sender {
    const NSInteger i = sender.indexOfSelectedItem;
    if (i <= 0) return;
    NSString *name = sender.titleOfSelectedItem;
    if (!name.length) return;
    const BOOL unload = sender.selectedItem.tag == -1;
    const NSUInteger writeSeq = ++self.peqWriteSeq;
    ++self.peqReadSeq;
    self.peqWriteInFlight += 1;
    // Bypass only the PEQ stage. Leave the external EQ and all PEQ band/preamp values in place.
    NSString *path = unload ? @"/api/peq" : @"/api/peq/preset";
    NSString *body = unload ? @"bypass=1&name=Custom" :
        [NSString stringWithFormat:@"action=load&name=%@", RLPEnc(name)];
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:path body:body completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (self_.peqWriteInFlight > 0) self_.peqWriteInFlight -= 1;
        if (writeSeq != self_.peqWriteSeq) return;
        ++self_.peqReadSeq;
        if (json && [json[@"ok"] boolValue]) {
            if (json[@"bypass"] != nil && [json[@"bypass"] respondsToSelector:@selector(boolValue)]) {
                self_.peqBypassed = [json[@"bypass"] boolValue];
            }
            RLPToast(unload ? RLPTr(@"PEQ 旁路") : [NSString stringWithFormat:@"%@ %@", RLPTr(@"已加载"), name]);
            [self_.eqView reload];
            [self_ reloadSettings];
            [self_ syncQuickEqControls];
            [self_ refreshChain];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
        } else {
            [self_ syncQuickEqControls];
            NSString *err = ([json isKindOfClass:[NSDictionary class]] &&
                             [json[@"error"] isKindOfClass:[NSString class]] &&
                             ((NSString *)json[@"error"]).length)
                ? json[@"error"]
                : RLPTr(@"加载失败");
            RLPToast(err);
        }
        [self_.eqPresetPopup selectItemAtIndex:0];
        [self_.quickEqPresetPopup selectItemAtIndex:0];
    }];
}

/// 切换 20 段 PEQ 旁路（读写 /api/peq 的 bypass，绝不写 settings.eq=0/1 破坏外部 EQ 文件路径）。
- (void)onEqBypass:(id)sender {
    BOOL wantBypass = !self.peqBypassed;
    if ([sender isKindOfClass:[NSButton class]]) {
        NSString *ident = ((NSButton *)sender).identifier;
        if ([ident isEqualToString:@"wb.node.eq.on"] || [ident isEqualToString:@"wb.quickeq.bypass"]) {
            wantBypass = (((NSButton *)sender).state != NSControlStateValueOn);
        }
    }
    const NSUInteger writeSeq = ++self.peqWriteSeq;
    ++self.peqReadSeq;
    self.peqWriteInFlight += 1;
    NSString *body = [NSString stringWithFormat:@"bypass=%d", wantBypass ? 1 : 0];
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:@"/api/peq" body:body completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (self_.peqWriteInFlight > 0) self_.peqWriteInFlight -= 1;
        if (writeSeq != self_.peqWriteSeq) return;
        ++self_.peqReadSeq;
        if (json && [json[@"ok"] boolValue]) {
            if (json[@"bypass"] != nil && [json[@"bypass"] respondsToSelector:@selector(boolValue)]) {
                self_.peqBypassed = [json[@"bypass"] boolValue];
            }
            [self_.eqView reload];
            [self_ syncQuickEqControls];
            [self_ refreshChain];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
        } else {
            [self_ syncQuickEqControls];
            NSString *err = ([json isKindOfClass:[NSDictionary class]] &&
                             [json[@"error"] isKindOfClass:[NSString class]] &&
                             ((NSString *)json[@"error"]).length)
                ? json[@"error"]
                : RLPTr(@"PEQ 旁路切换失败");
            RLPToast(err);
        }
    }];
}

#pragma mark - 信号链详情弹窗与节点弹层

- (void)showSignalChainDetail:(NSButton *)sender {
    RLPTheme *t = [RLPTheme current];
    NSStackView *card = [[NSStackView alloc] init];
    card.orientation = NSUserInterfaceLayoutOrientationVertical;
    card.alignment = NSLayoutAttributeLeading;
    card.spacing = 6;
    card.edgeInsets = NSEdgeInsetsMake(16, 18, 16, 18);
    card.translatesAutoresizingMaskIntoConstraints = NO;
    [[card.widthAnchor constraintEqualToConstant:560] setActive:YES];

    NSTextField *hero = RLPLabel(RLPTr(@"读取信号链…"),
        [NSFont systemFontOfSize:14 weight:NSFontWeightSemibold], t.text);
    hero.maximumNumberOfLines = 2;
    hero.lineBreakMode = NSLineBreakByWordWrapping;
    [[hero.widthAnchor constraintEqualToConstant:520] setActive:YES];
    [card addArrangedSubview:hero];

    NSStackView *nodeList = [[NSStackView alloc] init];
    nodeList.orientation = NSUserInterfaceLayoutOrientationVertical;
    nodeList.alignment = NSLayoutAttributeLeading;
    nodeList.spacing = 5;
    nodeList.translatesAutoresizingMaskIntoConstraints = NO;
    [[nodeList.widthAnchor constraintEqualToConstant:520] setActive:YES];
    [card addArrangedSubview:nodeList];

    NSViewController *vc = RLPCardController(card, 580, 320);
    NSView *anchor = sender ?: self.view;
    RLPShowCardPopover(anchor, vc, 580);

    const NSUInteger seq = ++self.signalSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/signal" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || seq != self_.signalSeq) return;
        NSDictionary *resp = json ?: @{};
        NSString *why = nil;
        NSString *title = [RLPSignalChain heroTitleForResponse:resp why:&why];
        hero.stringValue = [title stringByAppendingFormat:@"\n%@", why ?: @""];
        hero.textColor = ([title rangeOfString:@"BIT-PERFECT"].location != NSNotFound) ? t.ok
                       : ([title rangeOfString:@"非 Bit-Perfect"].location != NSNotFound ? t.warn : t.text);

        for (NSView *v in [nodeList.arrangedSubviews copy]) {
            [nodeList removeArrangedSubview:v];
            [v removeFromSuperview];
        }
        NSArray<RLPSignalNode *> *nodes = [RLPSignalChain nodesForResponse:resp];
        if (!nodes.count) {
            [nodeList addArrangedSubview:RLPLabel(RLPTr(@"还没有开始播放"), t.body, t.mut)];
            return;
        }
        for (RLPSignalNode *n in nodes) {
            NSStackView *row = [[NSStackView alloc] init];
            row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
            row.alignment = NSLayoutAttributeTop;
            row.spacing = 8;
            NSView *dot = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 8, 8)];
            dot.wantsLayer = YES;
            dot.layer.cornerRadius = 4;
            NSColor *dotColor = n.kind == RLPSignalNodeLossless ? t.ok
                              : (n.kind == RLPSignalNodeGpu ? t.accent : t.mut);
            dot.layer.backgroundColor = dotColor.CGColor;
            [dot.widthAnchor constraintEqualToConstant:8].active = YES;
            [dot.heightAnchor constraintEqualToConstant:8].active = YES;
            [row addArrangedSubview:dot];

            NSStackView *text = [[NSStackView alloc] init];
            text.orientation = NSUserInterfaceLayoutOrientationVertical;
            text.alignment = NSLayoutAttributeLeading;
            text.spacing = 1;
            NSString *head = n.badge.length ? [NSString stringWithFormat:@"%@   ·   %@", n.key, n.badge] : n.key;
            NSTextField *k = RLPLabel(head, [NSFont systemFontOfSize:12 weight:NSFontWeightSemibold], t.text);
            NSTextField *v = RLPLabel(n.value, t.small, t.text2);
            v.lineBreakMode = NSLineBreakByWordWrapping;
            v.maximumNumberOfLines = 3;
            [[v.widthAnchor constraintEqualToConstant:480] setActive:YES];
            [text addArrangedSubview:k];
            [text addArrangedSubview:v];
            [row addArrangedSubview:text];
            [nodeList addArrangedSubview:row];
        }
    }];
}

- (void)onChainNodeClicked:(NSButton *)sender {
    NSString *key = sender.identifier;
    NSString *why = RLPChainNodeDisabledReason(key, self.settings);
    if (why.length) { RLPToast(why); return; }
    RLPTheme *t = [RLPTheme current];
    NSStackView *s = [[NSStackView alloc] init];
    s.orientation = NSUserInterfaceLayoutOrientationVertical;
    s.alignment = NSLayoutAttributeLeading;
    s.spacing = 8;
    s.translatesAutoresizingMaskIntoConstraints = NO;
    NSTextField *ti = RLPLabel([NSString stringWithFormat:@"%@ %@", RLPTr(@"调整"), key],
        [NSFont systemFontOfSize:14 weight:NSFontWeightSemibold], t.text);
    [s addArrangedSubview:ti];

    if ([key isEqualToString:@"resample"]) {
        NSMutableArray<NSString *> *rateVals = [NSMutableArray arrayWithObjects:@"max", @"follow", nil];
        NSMutableArray<NSString *> *rateTitles = [NSMutableArray arrayWithObjects:RLPTr(@"自动（设备最高）"), RLPTr(@"跟随源"), nil];
        for (id r in self.rates) {
            [rateVals addObject:[r stringValue]];
            [rateTitles addObject:[NSString stringWithFormat:@"%@ Hz", r]];
        }
        NSPopUpButton *ratePop = [self popoverPopupWithValues:rateVals titles:rateTitles action:@selector(onNodeRate:)];
        NSInteger ri = [rateVals indexOfObject:[self str:@"rate" def:@"follow"]];
        [ratePop selectItemAtIndex:(ri == NSNotFound) ? 0 : ri];
        [s addArrangedSubview:[self inlineLabel:RLPTr(@"目标采样率")]];
        [s addArrangedSubview:ratePop];

        NSMutableArray<NSString *> *fVals = [NSMutableArray array];
        NSMutableArray<NSString *> *fTitles = [NSMutableArray array];
        for (NSDictionary *it in self.filters) {
            NSString *n = it[@"name"];
            if (![n isKindOfClass:[NSString class]] || !n.length) continue;
            [fVals addObject:n];
            NSInteger tpi = [it[@"tapsPerInput"] respondsToSelector:@selector(integerValue)] ? [it[@"tapsPerInput"] integerValue] : 0;
            BOOL is2s = [it[@"twoStage"] respondsToSelector:@selector(boolValue)] && [it[@"twoStage"] boolValue];
            id nomTaps = it[@"nominalTaps"] ?: (it[@"taps"] ?: @0);
            NSString *tapDesc = tpi > 0
                ? [NSString stringWithFormat:@"%ld/输入 · 标称 %@ taps", (long)tpi, nomTaps]
                : [NSString stringWithFormat:@"标称 %@ taps", nomTaps];
            NSString *stageTag = is2s ? @" · 两段式" : @"";
            [fTitles addObject:[NSString stringWithFormat:@"%@ · %@%@ · %@ · %@", n,
                                it[@"phaseName"] ?: @"", stageTag, tapDesc,
                                RLPWorkbenchFilterUsesNx(it) ? @"filterNx" : @"filter"]];
        }
        NSPopUpButton *filtPop = [self popoverPopupWithValues:fVals titles:fTitles action:@selector(onNodeFilter:)];
        NSString *curFilter = RLPWorkbenchEditingFilter(self.settings, self.editingNxFilter, NULL);
        NSInteger fi = [fVals indexOfObject:curFilter];
        [filtPop selectItemAtIndex:(fi == NSNotFound) ? 0 : fi];
        [s addArrangedSubview:[self inlineLabel:RLPTr(@"滤波（1x / Nx 写的键不同）")]];
        [s addArrangedSubview:filtPop];
    } else if ([key isEqualToString:@"eq"]) {
        NSButton *on = [NSButton checkboxWithTitle:RLPTr(@"20 段 PEQ 启用") target:self action:@selector(onEqBypass:)];
        on.identifier = @"wb.node.eq.on";
        on.state = self.peqBypassed ? NSControlStateValueOff : NSControlStateValueOn;
        [s addArrangedSubview:on];
        NSString *extEq = [self str:@"eq" def:@""];
        if (extEq.length && ![extEq isEqualToString:@"0"]) {
            [s addArrangedSubview:[self inlineLabel:[NSString stringWithFormat:@"%@%@", RLPTr(@"外部 EQ："), extEq]]];
        }
    } else if ([key isEqualToString:@"ir"]) {
        NSButton *off = [NSButton buttonWithTitle:RLPTr(@"关闭卷积（清空 IR）") target:self action:@selector(onNodeIrOff:)];
        off.bezelStyle = NSBezelStyleRounded;
        off.enabled = [self str:@"ir" def:@""].length > 0;
        [s addArrangedSubview:off];
    } else if ([key isEqualToString:@"shaper"]) {
        NSArray *shapers = @[@"none", @"auto", @"NS1", @"NS4", @"NS5", @"NS9", @"LNS15", @"TPDF"];
        NSPopUpButton *p = [self popoverPopupWithValues:shapers titles:shapers action:@selector(onNodeShaper:)];
        NSInteger i = [shapers indexOfObject:[self str:@"shaper" def:@"none"]];
        [p selectItemAtIndex:(i == NSNotFound) ? 0 : i];
        [s addArrangedSubview:p];
    } else if ([key isEqualToString:@"sdm"]) {
        NSArray *vals = @[@"0", @"64", @"128", @"256", @"512"];
        NSArray *titles = @[RLPTr(@"PCM 输出（关）"), @"DSD64", @"DSD128", @"DSD256", @"DSD512"];
        NSPopUpButton *p = [self popoverPopupWithValues:vals titles:titles action:@selector(onNodeDsd:)];
        NSString *dsdStr = [NSString stringWithFormat:@"%ld", (long)RLPParseDsdRate(self.settings[@"dsd"])];
        NSInteger i = [vals indexOfObject:dsdStr];
        [p selectItemAtIndex:(i == NSNotFound) ? 0 : i];
        [s addArrangedSubview:p];
    } else if ([key isEqualToString:@"out"]) {
        NSArray *bvals = @[@"coreaudio", @"coreaudio-shared", @"upnp"];
        NSArray *btitles = @[RLPTr(@"硬件直通（独占）"), RLPTr(@"系统混音（共享）"), RLPTr(@"UPnP 投放")];
        NSPopUpButton *bp = [self popoverPopupWithValues:bvals titles:btitles action:@selector(onNodeBackend:)];
        NSInteger bi = [bvals indexOfObject:[self currentEffectiveBackend]];
        [bp selectItemAtIndex:(bi == NSNotFound) ? 0 : bi];
        [s addArrangedSubview:bp];
        if ([self isUpnpBackend]) {
            [s addArrangedSubview:[self inlineLabel:RLPTr(@"目标渲染器")]];
            NSMutableArray<NSString *> *uvals = [NSMutableArray array];
            NSMutableArray<NSString *> *utitles = [NSMutableArray array];
            NSArray<NSDictionary<NSString *, NSString *> *> *devs = [self.upnpDevices isKindOfClass:[NSArray class]] ? self.upnpDevices : @[];
            NSString *saved = [self str:@"upnpdev" def:@""];
            BOOL savedSeen = NO;
            if (devs.count > 0) {
                [uvals addObject:@""];
                [utitles addObject:RLPTr(@"未选择网络播放器")];
                for (NSDictionary<NSString *, NSString *> *d in devs) {
                    NSString *did = d[@"id"] ?: @"";
                    if (!did.length) continue;
                    if ([did isEqualToString:saved]) savedSeen = YES;
                    [uvals addObject:did];
                    [utitles addObject:(d[@"name"].length ? d[@"name"] : did)];
                }
            }
            if (saved.length && !savedSeen) {
                [uvals addObject:saved];
                [utitles addObject:[NSString stringWithFormat:@"%@%@", RLPTr(@"（上次选择 · 离线/需刷新）"), saved]];
            }
            if (!uvals.count) {
                [uvals addObject:@""];
                [utitles addObject:RLPTr(@"（未发现 UPnP 渲染器）")];
            }
            NSPopUpButton *up = [self popoverPopupWithValues:uvals titles:utitles action:@selector(onNodeUpnpDevice:)];
            up.identifier = @"wb.node.out.upnp";
            RLPWorkbenchMakePopupTruncate(up);
            NSInteger ui = [uvals indexOfObject:saved];
            [up selectItemAtIndex:(ui == NSNotFound) ? 0 : ui];
            [s addArrangedSubview:up];
        }
    } else {
        [s addArrangedSubview:[self inlineLabel:RLPTr(@"源规格由当前曲目决定，没有可调项。")]];
    }
    [self.popover close];
    NSView *anchor = self.chainNodes[key] ?: self.view;
    const CGFloat popH = ([key isEqualToString:@"out"] && [self isUpnpBackend]) ? 170.0 : 120.0;
    self.popover = RLPShowCardPopover(anchor, RLPCardController(s, 330, popH), 330);
}

- (NSPopUpButton *)popoverPopupWithValues:(NSArray<NSString *> *)values
                                   titles:(NSArray<NSString *> *)titles
                                   action:(SEL)action {
    NSPopUpButton *p = [[NSPopUpButton alloc] initWithFrame:NSZeroRect pullsDown:NO];
    p.translatesAutoresizingMaskIntoConstraints = NO;
    p.font = [RLPTheme current].small;
    p.target = self;
    p.action = action;
    for (NSUInteger i = 0; i < values.count; ++i) {
        [p addItemWithTitle:(i < titles.count ? titles[i] : values[i])];
        [[p lastItem] setRepresentedObject:values[i]];
    }
    [[p.widthAnchor constraintEqualToConstant:300] setActive:YES];
    return p;
}

- (void)onNodeRate:(NSPopUpButton *)s { NSString *v = s.selectedItem.representedObject; if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"rate": v}]; }
- (void)onNodeFilter:(NSPopUpButton *)s {
    NSString *n = s.selectedItem.representedObject;
    if (![n isKindOfClass:[NSString class]] || !n.length) return;
    BOOL nx = NO;
    for (NSDictionary *it in self.filters) if ([it[@"name"] isEqualToString:n]) nx = RLPWorkbenchFilterUsesNx(it);
    self.editingNxFilter = nx;
    [self postSettings:@{(nx ? @"filterNx" : @"filter"): n}];
}
- (void)onNodeShaper:(NSPopUpButton *)s { NSString *v = s.selectedItem.representedObject; if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"shaper": v}]; }
- (void)onNodeDsd:(NSPopUpButton *)s { NSString *v = s.selectedItem.representedObject; if ([v isKindOfClass:[NSString class]]) [self postSettings:@{@"dsd": v, @"dsdnative": @"0"}]; }
- (void)onNodeBackend:(NSPopUpButton *)s { NSString *v = s.selectedItem.representedObject; if ([v isKindOfClass:[NSString class]]) [self switchBackendTo:v]; }
- (void)onNodeUpnpDevice:(NSPopUpButton *)s { [self selectUpnpDeviceFromPopup:s]; }
- (void)onNodeIrOff:(id)s { (void)s; [self postSettings:@{@"ir": @"0"}]; [self.popover close]; }

#pragma mark - 数据读写与乱序保护

- (NSString *)str:(NSString *)key def:(NSString *)def {
    id v = self.settings[key];
    if ([v isKindOfClass:[NSString class]]) return v;
    if ([v isKindOfClass:[NSNumber class]]) return [(NSNumber *)v stringValue];
    return def;
}

- (void)postSettings:(NSDictionary<NSString *, NSString *> *)kv {
    if (!kv.count) return;
    const NSInteger pendingAB = self.inABPickPost ? self.abPendingPickSlot : -1;
    if (!self.inABPickPost) {
        for (NSString *key in RLPABSlotKeys()) {
            if (kv[key] != nil) {
                self.abPickedSlot = -1;
                ++self.abPickSeq;
                break;
            }
        }
    }
    const NSUInteger pendingABSeq = self.abPickSeq;
    const BOOL isBackendWrite = (kv[@"backend"] != nil);
    const NSUInteger backendSeq = isBackendWrite ? ++self.backendWriteSeq : self.backendWriteSeq;
    ++self.settingsSeq; // 使更早发出的 GET /api/settings 失效
    self.statusMessage.stringValue = RLPTr(@"应用中…");
    NSMutableArray *parts = [NSMutableArray array];
    for (NSString *k in kv) [parts addObject:[NSString stringWithFormat:@"%@=%@", k, RLPEnc(kv[k])]];
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] postJSON:@"/api/settings" body:[parts componentsJoinedByString:@"&"]
        completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (pendingAB >= 0 && pendingABSeq != self_.abPickSeq) return;
        if (isBackendWrite && backendSeq != self_.backendWriteSeq) return;
        if (json && [json[@"ok"] boolValue]) {
            NSDictionary *retKV = [json[@"kv"] isKindOfClass:[NSDictionary class]] ? json[@"kv"] : nil;
            if (kv[@"backend"] != nil || kv[@"hogexcl"] != nil || retKV != nil) {
                if (kv[@"backend"] != nil) self_.pendingBackend = nil;
                NSMutableDictionary *merged = [self_.settings isKindOfClass:[NSDictionary class]]
                    ? [self_.settings mutableCopy]
                    : [NSMutableDictionary dictionary];
                if (retKV) [merged addEntriesFromDictionary:retKV];
                if (kv[@"backend"] != nil) merged[@"backend"] = kv[@"backend"];
                if (kv[@"hogexcl"] != nil) merged[@"hogexcl"] = kv[@"hogexcl"];
                self_.settings = merged;
                [self_ syncAllControlsFromSettings];
                if (kv[@"backend"] != nil) [self_ reloadRates];
            }
            if (pendingAB >= 0 && pendingAB < (NSInteger)self_.abSlots.count) {
                self_.abPickedSlot = pendingAB;
                NSMutableDictionary *merged = [self_.settings isKindOfClass:[NSDictionary class]]
                    ? [self_.settings mutableCopy]
                    : [NSMutableDictionary dictionary];
                if (retKV) [merged addEntriesFromDictionary:retKV];
                [merged addEntriesFromDictionary:kv];
                self_.settings = merged;
                [self_ syncAllControlsFromSettings];
            }
            self_.statusMessage.stringValue = RLPTr(@"已生效");
            RLPToast(RLPTr(@"已生效"));
            [self_ reloadSettings];
            [[NSNotificationCenter defaultCenter] postNotificationName:RLPSettingsChangedNotification object:self_];
        } else {
            self_.pendingBackend = nil;
            self_.statusMessage.stringValue = RLPTr(@"保存失败，已保留原值");
            RLPToast(RLPTr(@"保存失败"));
            [self_ syncAllControlsFromSettings];
        }
    }];
}

- (void)applySettingsPayload:(NSDictionary *)kv forSeq:(NSUInteger)seq {
    if (seq > 0 && seq < self.settingsSeq) return; // 丢弃乱序到达的旧回包
    if (seq > self.settingsSeq) self.settingsSeq = seq;
    self.pendingBackend = nil;
    NSString *oldDev = [self str:@"device" def:@""];
    NSString *oldBackend = [self str:@"backend" def:@""];
    NSString *oldUpnpDev = [self str:@"upnpdev" def:@""];
    self.settings = [kv isKindOfClass:[NSDictionary class]] ? kv : @{};
    if (self.inABPickPost && self.abPendingPickSlot >= 0) {
        self.abPickedSlot = self.abPendingPickSlot;
        self.abPendingPickSlot = -1;
    }
    NSString *newDev = [self str:@"device" def:@""];
    NSString *newBackend = [self str:@"backend" def:@""];
    NSString *newUpnpDev = [self str:@"upnpdev" def:@""];
    [self syncAllControlsFromSettings];
    if ([newBackend isEqualToString:@"upnp"] && !self.upnpDevicesLoaded && !self.upnpDiscovering && [RLPCoreClient shared].started) {
        [self reloadUpnpDevicesForce:NO];
    }
    if (![newDev isEqualToString:oldDev] ||
        ![newBackend isEqualToString:oldBackend] ||
        ![newUpnpDev isEqualToString:oldUpnpDev]) {
        [self reloadRates];
    }
}

- (void)applyStatusPayload:(NSDictionary *)st forSeq:(NSUInteger)seq {
    if (seq > 0 && seq < self.statusSeq) return; // 丢弃乱序到达的旧回包
    if (seq > self.statusSeq) self.statusSeq = seq;
    self.status = [st isKindOfClass:[NSDictionary class]] ? st : @{};
    NSString *path = RLPWorkbenchStatusPath(self.status);
    if (![path isEqualToString:self.anlPath ?: @""]) {
        if (self.anlBusy && [RLPCoreClient shared].started) {
            [[RLPCoreClient shared] postJSON:@"/api/anl/cancel" body:@"" completion:nil];
        }
        self.anlPath = path;
        self.anlHealth = nil;
        self.anlError = nil;
        self.anlBusy = NO;
        self.anlAutoDonePath = nil;
        ++self.anlSeq;
    }
    [self refreshChain];
    [self refreshTrackCard];
    if (!self.viewDisappeared) [self maybeAutoAnalyzeFromStatus];
    if ([self.activeTab isEqualToString:@"monitor"]) [self refreshMonitor];
}

- (void)selectPopup:(NSPopUpButton *)popup settingKey:(NSString *)key defaultValue:(NSString *)defVal {
    if (!popup) return;
    for (NSInteger i = (NSInteger)popup.numberOfItems - 1; i >= 0; --i) {
        if ([popup itemAtIndex:i].tag == 999) [popup removeItemAtIndex:i];
    }
    NSString *val = [self str:key def:@""];
    NSString *target = val.length ? val : defVal;
    if (!target.length) return;
    for (NSInteger i = 0; i < (NSInteger)popup.numberOfItems; ++i) {
        NSMenuItem *it = [popup itemAtIndex:i];
        if (([it.representedObject isKindOfClass:[NSString class]] && [(NSString *)it.representedObject isEqualToString:target]) ||
            [it.title isEqualToString:target]) {
            [popup selectItemAtIndex:i];
            return;
        }
    }
    // 未知值 / 非预置值：按真实值新增并选中，绝不显示伪默认。
    [popup addItemWithTitle:target];
    NSMenuItem *added = [popup lastItem];
    added.representedObject = target;
    added.tag = 999;
    [popup selectItem:added];
}

- (void)syncAllControlsFromSettings {
    [self syncOutputControls];
    [self rebuildFilterControls];
    [self refreshChain];
    [self refreshAB];
    [self syncQuickEqControls];
    [self refreshTrackCard];
    if (self.monAutoCheck) {
        self.monAutoCheck.state = RLPWorkbenchAutoAnlEnabled(self.settings) ? NSControlStateValueOn : NSControlStateValueOff;
    }
    [self maybeAutoAnalyzeFromStatus];
    if ([self.activeTab isEqualToString:@"monitor"]) [self refreshMonitor];
    if (self.eqExtLabel) {
        NSString *extEq = [self str:@"eq" def:@""];
        self.eqExtLabel.stringValue = (extEq.length && ![extEq isEqualToString:@"0"])
            ? [NSString stringWithFormat:@"%@%@", RLPTr(@"外部 EQ："), extEq.lastPathComponent]
            : RLPTr(@"外部 EQ：未加载");
    }

    const NSInteger dsdRate = RLPParseDsdRate(self.settings[@"dsd"]);
    NSArray *vals = @[@"0", @"64", @"128", @"256", @"512"];
    NSString *dsdStr = [NSString stringWithFormat:@"%ld", (long)dsdRate];
    NSInteger idx = [vals indexOfObject:dsdStr];
    self.dsdSeg.selectedSegment = (idx == NSNotFound) ? 0 : idx;
    [self.shaperPopup selectItemWithTitle:[self str:@"shaper" def:@"auto"]];
    [self.modFamilyPopup selectItemWithTitle:[self str:@"modfamily" def:@"ec"]];
    [self.modOrderPopup selectItemWithTitle:[self str:@"modorder" def:@"7"]];

    const BOOL dsdOn = dsdRate > 0;
    self.modFamilyPopup.enabled = dsdOn;
    self.modOrderPopup.enabled = dsdOn;

    NSString *bk = [self currentEffectiveBackend];
    const BOOL isSharedOrRemote = [bk isEqualToString:@"coreaudio-shared"] ||
                                  [bk isEqualToString:@"upnp"] ||
                                  [bk isEqualToString:@"null"];
    NSDictionary *d = [self currentDeviceDict];
    const BOOL isDevAirPlay = d && ([d[@"sharedOnly"] boolValue] ||
                                    ([d[@"transport"] isKindOfClass:[NSString class]] && [d[@"transport"] isEqualToString:@"airplay"]));
    const BOOL hasDop = !isSharedOrRemote && !isDevAirPlay && d &&
        (([d[@"dopCarrierRate"] isKindOfClass:[NSNumber class]] && [d[@"dopCarrierRate"] doubleValue] > 0) ||
         [d[@"dop"] boolValue]);
    for (NSInteger i = 1; i < 5; ++i) [self.dsdSeg setEnabled:hasDop forSegment:i];

    [self selectPopup:self.modCutPopup settingKey:@"modcut" defaultValue:@"0"];
    [self selectPopup:self.ahmBitsPopup settingKey:@"ahmbits" defaultValue:@"6"];
    [self selectPopup:self.dsdKindPopup settingKey:@"dsdkind" defaultValue:@"fir"];
    [self selectPopup:self.dsdConvPopup settingKey:@"dsdconv" defaultValue:@"narrow"];

    // 同步高级参数控件
    self.twoStageCheck.state = [[self str:@"twostage" def:@"0"] isEqualToString:@"1"] ? NSControlStateValueOn : NSControlStateValueOff;
    self.directSdmCheck.state = [[self str:@"directsdm" def:@"0"] isEqualToString:@"1"] ? NSControlStateValueOn : NSControlStateValueOff;
    self.ispCheck.state = [[self str:@"isp" def:@"0"] isEqualToString:@"1"] ? NSControlStateValueOn : NSControlStateValueOff;
    self.loudnessCheck.state = [[self str:@"loudness" def:@"0"] isEqualToString:@"1"] ? NSControlStateValueOn : NSControlStateValueOff;
    self.irGpuCheck.state = [[self str:@"irgpu" def:@"0"] isEqualToString:@"1"] ? NSControlStateValueOn : NSControlStateValueOff;
    self.dsd2StageCheck.state = [[self str:@"dsd2stage" def:@"0"] isEqualToString:@"1"] ? NSControlStateValueOn : NSControlStateValueOff;

    NSArray *bits = @[@"-1", @"16", @"24", @"32"];
    NSInteger bi = [bits indexOfObject:[self str:@"bits" def:@"-1"]];
    [self.bitsPopup selectItemAtIndex:(bi == NSNotFound) ? 0 : bi];
    NSArray *taps = @[@"0", @"4095", @"32767", @"262143", @"1048575"];
    NSInteger ti = [taps indexOfObject:[self str:@"taps" def:@"0"]];
    [self.tapsPopup selectItemAtIndex:(ti == NSNotFound) ? 0 : ti];
    NSArray *attens = @[@"0", @"120", @"160", @"180", @"220"];
    NSInteger ai = [attens indexOfObject:[self str:@"atten" def:@"0"]];
    [self.attenPopup selectItemAtIndex:(ai == NSNotFound) ? 0 : ai];
    NSArray *trans = @[@"0", @"0.02", @"0.04", @"0.08", @"0.15"];
    NSInteger tri = [trans indexOfObject:[self str:@"transition" def:@"0"]];
    [self.transitionPopup selectItemAtIndex:(tri == NSNotFound) ? 0 : tri];
    NSString *po = [self str:@"phase" def:@""];
    for (NSInteger i = 0; i < (NSInteger)self.phaseOverridePopup.numberOfItems; ++i) {
        if ([[[self.phaseOverridePopup itemAtIndex:i] representedObject] isEqualToString:po]) {
            [self.phaseOverridePopup selectItemAtIndex:i]; break;
        }
    }
    NSString *rf = [self str:@"rateFamilyPolicy" def:@"prefer"];
    for (NSInteger i = 0; i < (NSInteger)self.rateFamilyPopup.numberOfItems; ++i) {
        if ([[[self.rateFamilyPopup itemAtIndex:i] representedObject] isEqualToString:rf]) {
            [self.rateFamilyPopup selectItemAtIndex:i]; break;
        }
    }
    NSString *buf = [self str:@"buffer" def:@""];
    if (buf.length && [self.bufferPopup itemWithTitle:buf]) [self.bufferPopup selectItemWithTitle:buf];
    NSString *ch = [self str:@"channels" def:@"0"];
    if ([self.channelsPopup itemWithTitle:ch]) [self.channelsPopup selectItemWithTitle:ch];
    NSString *rg = [self str:@"rgmode" def:@"off"];
    if ([self.rgModePopup itemWithTitle:rg]) [self.rgModePopup selectItemWithTitle:rg];
}

- (void)viewWillAppear {
    [super viewWillAppear];
    self.viewDisappeared = NO;
    [self updateRackOrientation];
}

- (void)activate {
    self.viewDisappeared = NO;
    [self reloadAll];
    if (!self.poll && [RLPCoreClient shared].started) {
        __weak __typeof__(self) weakSelf = self;
        self.poll = [NSTimer scheduledTimerWithTimeInterval:1.2 repeats:YES block:^(NSTimer *t) {
            (void)t; [weakSelf reloadStatus];
        }];
    }
}
- (void)stopPolling {
    [self.poll invalidate];
    self.poll = nil;
    self.statusInFlight = NO;
    ++self.statusSeq;
}

- (void)viewDidDisappear {
    self.viewDisappeared = YES;
    [self stopPolling];
    self.statusInFlight = NO;
    ++self.statusSeq;
    ++self.anlSeq;
    ++self.trackCoverSeq;
    if (self.trackCoverInFlight) {
        self.trackCoverInFlight = NO;
        self.trackCoverKey = nil;
    }
    self.anlBusy = NO;
    [super viewDidDisappear];
}
- (void)reloadData { [self reloadAll]; }

- (void)reloadAll {
    if (![RLPCoreClient shared].started) {
        [self setSubtitle:RLPTr(@"核心未启动")];
        [self refreshChain]; [self refreshAB]; [self refreshMonitor];
        return;
    }
    [self reloadFilters];
    [self reloadDevices];
    [self reloadSettings];
    [self reloadStatus];
    [self reloadProfiles];
    [self.eqView reload];
    [self reloadEqPresets];
}

- (void)reloadFilters {
    const NSUInteger seq = ++self.filtersSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/filters" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || seq != self_.filtersSeq) return;
        self_.filters = [json[@"items"] isKindOfClass:[NSArray class]] ? json[@"items"] : @[];
        [self_ rebuildFilterControls];
        [self_ refreshChain];
    }];
}

- (NSString *)currentEffectiveBackend {
    if (self.pendingBackend.length) return self.pendingBackend;
    NSString *bk = [self str:@"backend" def:@"coreaudio"];
    return bk.length ? bk : @"coreaudio";
}

- (BOOL)isUpnpBackend {
    return [[self currentEffectiveBackend] isEqualToString:@"upnp"];
}

- (NSArray<NSPopUpButton *> *)devicePopups {
    NSMutableArray<NSPopUpButton *> *list = [NSMutableArray arrayWithCapacity:2];
    if (self.topDevicePopup && ![self isUpnpBackend]) [list addObject:self.topDevicePopup];
    if (self.devicePopup) [list addObject:self.devicePopup];
    return list;
}

- (NSString *)emptyDeviceDisplayTitle {
    return [NSString stringWithFormat:@"%@ / %@", RLPTr(@"（尚未发现设备）"), RLPTr(@"系统默认")];
}

- (void)populateDevicePopups {
    NSArray<NSPopUpButton *> *popups = [self devicePopups];
    if (!popups.count) return;
    NSArray<NSDictionary *> *devs = [self.devices isKindOfClass:[NSArray class]] ? self.devices : @[];
    for (NSPopUpButton *pop in popups) {
        [pop removeAllItems];
        pop.enabled = YES;
        if (devs.count == 0) {
            NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:[self emptyDeviceDisplayTitle] action:nil keyEquivalent:@""];
            it.representedObject = @{@"id": @""};
            [pop.menu addItem:it];
        } else {
            NSMenuItem *defIt = [[NSMenuItem alloc] initWithTitle:RLPTr(@"系统默认") action:nil keyEquivalent:@""];
            defIt.representedObject = @{@"id": @""};
            [pop.menu addItem:defIt];
            for (NSDictionary *d in devs) {
                if (![d isKindOfClass:[NSDictionary class]]) continue;
                NSString *rawName = [d[@"name"] isKindOfClass:[NSString class]] ? d[@"name"] : @"";
                NSString *name = rawName.length ? rawName : RLPTr(@"未知设备");
                NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:name action:nil keyEquivalent:@""];
                it.representedObject = d;
                [pop.menu addItem:it];
            }
        }
    }
    [self syncDeviceSelectionOnly];
}

- (void)syncDeviceSelectionOnly {
    NSArray<NSPopUpButton *> *popups = [self devicePopups];
    if (!popups.count) return;
    NSArray<NSDictionary *> *devs = [self.devices isKindOfClass:[NSArray class]] ? self.devices : @[];
    NSString *cur = [self str:@"device" def:@""];
    for (NSPopUpButton *pop in popups) {
        pop.enabled = YES;
        for (NSInteger i = (NSInteger)pop.numberOfItems - 1; i >= 0; --i) {
            if ([pop itemAtIndex:i].tag == 998) [pop removeItemAtIndex:i];
        }
        if (pop.numberOfItems == 0) continue;
        NSInteger sel = 0;
        if (devs.count > 0 && cur.length > 0) {
            BOOL found = NO;
            for (NSInteger i = 0; i < (NSInteger)pop.numberOfItems; ++i) {
                id ro = [pop itemAtIndex:i].representedObject;
                NSString *rid = ([ro isKindOfClass:[NSDictionary class]] && [ro[@"id"] isKindOfClass:[NSString class]])
                    ? ro[@"id"] : @"";
                if ([rid isEqualToString:cur]) {
                    sel = i;
                    found = YES;
                    break;
                }
            }
            if (!found) {
                NSString *unavail = [NSString stringWithFormat:@"%@ · %@", cur, RLPTr(@"（不可用）")];
                NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:unavail action:nil keyEquivalent:@""];
                it.representedObject = @{@"id": cur, @"unavailable": @YES};
                it.tag = 998;
                [pop.menu addItem:it];
                sel = (NSInteger)pop.numberOfItems - 1;
            }
        }
        if (sel >= 0 && sel < (NSInteger)pop.numberOfItems) [pop selectItemAtIndex:sel];
        pop.toolTip = pop.titleOfSelectedItem.length ? pop.titleOfSelectedItem : RLPTr(@"输出设备");
    }
}

- (void)populateUpnpPopups {
    NSMutableArray<NSPopUpButton *> *popups = [NSMutableArray arrayWithCapacity:2];
    if (self.upnpDevicePopup) [popups addObject:self.upnpDevicePopup];
    if ([self isUpnpBackend] && self.topDevicePopup) [popups addObject:self.topDevicePopup];
    if (!popups.count) return;
    NSArray<NSDictionary<NSString *, NSString *> *> *devs = [self.upnpDevices isKindOfClass:[NSArray class]] ? self.upnpDevices : @[];
    for (NSPopUpButton *pop in popups) {
        [pop removeAllItems];
        pop.enabled = YES;
        if (devs.count == 0) {
            NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:RLPTr(@"（未发现 UPnP 渲染器）") action:nil keyEquivalent:@""];
            it.representedObject = @{@"id": @""};
            [pop.menu addItem:it];
        } else {
            NSMenuItem *defIt = [[NSMenuItem alloc] initWithTitle:RLPTr(@"未选择网络播放器") action:nil keyEquivalent:@""];
            defIt.representedObject = @{@"id": @""};
            [pop.menu addItem:defIt];
            for (NSDictionary<NSString *, NSString *> *d in devs) {
                NSString *did = d[@"id"] ?: @"";
                if (!did.length) continue;
                NSString *baseTitle = d[@"name"].length ? d[@"name"] : did;
                NSString *title = baseTitle;
                if ([pop itemWithTitle:title]) {
                    title = [NSString stringWithFormat:@"%@ · %@", baseTitle, did];
                }
                NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
                it.representedObject = d;
                [pop.menu addItem:it];
            }
        }
    }
    [self syncUpnpSelectionOnly];
}

- (void)syncUpnpSelectionOnly {
    NSMutableArray<NSPopUpButton *> *popups = [NSMutableArray arrayWithCapacity:2];
    if (self.upnpDevicePopup) [popups addObject:self.upnpDevicePopup];
    if ([self isUpnpBackend] && self.topDevicePopup) [popups addObject:self.topDevicePopup];
    if (!popups.count) return;
    NSString *cur = [self str:@"upnpdev" def:@""];
    for (NSPopUpButton *pop in popups) {
        pop.enabled = YES;
        for (NSInteger i = (NSInteger)pop.numberOfItems - 1; i >= 0; --i) {
            if ([pop itemAtIndex:i].tag == 997) [pop removeItemAtIndex:i];
        }
        if (pop.numberOfItems == 0) continue;
        NSInteger sel = 0;
        if (cur.length > 0) {
            BOOL found = NO;
            for (NSInteger i = 0; i < (NSInteger)pop.numberOfItems; ++i) {
                id ro = [pop itemAtIndex:i].representedObject;
                NSString *rid = ([ro isKindOfClass:[NSDictionary class]] && [ro[@"id"] isKindOfClass:[NSString class]])
                    ? ro[@"id"] : @"";
                if ([rid isEqualToString:cur]) {
                    sel = i;
                    found = YES;
                    break;
                }
            }
            if (!found) {
                NSString *offlineTitle = [NSString stringWithFormat:@"%@%@", RLPTr(@"（上次选择 · 离线/需刷新）"), cur];
                NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:offlineTitle action:nil keyEquivalent:@""];
                it.representedObject = @{@"id": cur, @"offline": @YES};
                it.tag = 997;
                [pop.menu addItem:it];
                sel = (NSInteger)pop.numberOfItems - 1;
            }
        }
        if (sel >= 0 && sel < (NSInteger)pop.numberOfItems) [pop selectItemAtIndex:sel];
        pop.toolTip = pop.titleOfSelectedItem.length ? pop.titleOfSelectedItem : RLPTr(@"目标渲染器");
    }
}

- (void)refreshUpnpStatusText {
    if (!self.upnpStatusLabel) return;
    if (self.upnpDiscovering) {
        self.upnpStatusLabel.stringValue = RLPTr(@"正在发现渲染器…");
    } else if (self.upnpDiscoveryFailed) {
        self.upnpStatusLabel.stringValue = self.upnpHint.length ? self.upnpHint : RLPTr(@"扫描失败（/api/cast/devices 无响应）");
    } else if (self.upnpDevices.count > 0) {
        self.upnpStatusLabel.stringValue = [NSString stringWithFormat:RLPTr(@"共发现 %lu 个渲染器"), (unsigned long)self.upnpDevices.count];
    } else if (self.upnpDevicesLoaded) {
        self.upnpStatusLabel.stringValue = self.upnpHint.length ? self.upnpHint : RLPTr(@"未发现 UPnP/DLNA 渲染器（确认设备已开机并开启 DLNA/UPnP）");
    } else {
        self.upnpStatusLabel.stringValue = RLPTr(@"点「重新发现」扫描局域网里的 MediaRenderer");
    }
}

- (void)reloadUpnpDevicesForce:(BOOL)force {
    if (![RLPCoreClient shared].started) return;
    const NSUInteger seq = ++self.upnpDevicesSeq;
    self.upnpDiscovering = YES;
    self.upnpDiscoveryFailed = NO;
    [self refreshUpnpStatusText];
    NSString *url = force ? @"/api/cast/devices?scan=1" : @"/api/cast/devices";
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:url completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        [self_ applyUpnpDevicesPayload:json forSeq:seq];
    }];
}

- (void)applyUpnpDevicesPayload:(nullable NSDictionary *)json forSeq:(NSUInteger)seq {
    if (seq > 0 && seq < self.upnpDevicesSeq) return;
    if (seq > self.upnpDevicesSeq) self.upnpDevicesSeq = seq;
    self.upnpDiscovering = NO;
    const BOOL okFlag = [json isKindOfClass:[NSDictionary class]] &&
        (json[@"ok"] == nil || [json[@"ok"] boolValue]);
    if (okFlag && [json[@"devices"] isKindOfClass:[NSArray class]]) {
        self.upnpDevices = RLPWorkbenchNormalizeUpnpDevices(json[@"devices"]);
        self.upnpDevicesLoaded = YES;
        self.upnpDiscoveryFailed = NO;
        NSString *hint = [json[@"hint"] isKindOfClass:[NSString class]] ? json[@"hint"] : @"";
        self.upnpHint = hint.length ? hint : nil;
    } else {
        self.upnpDiscoveryFailed = YES;
        NSString *err = ([json isKindOfClass:[NSDictionary class]] &&
                         [json[@"error"] isKindOfClass:[NSString class]] &&
                         ((NSString *)json[@"error"]).length)
            ? json[@"error"] : nil;
        self.upnpHint = err;
        if (!self.upnpDevices) self.upnpDevices = @[];
    }
    [self syncOutputControls];
    [self refreshTrackCard];
    [self refreshChain];
    if ([self isUpnpBackend]) [self reloadRates];
}

- (void)reloadDevices {
    const NSUInteger seq = ++self.devicesSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/devices" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        [self_ applyDevicesPayload:json forSeq:seq];
    }];
}

- (void)applyDevicesPayload:(nullable NSDictionary *)json forSeq:(NSUInteger)seq {
    if (seq > 0 && seq < self.devicesSeq) return;
    if (seq > self.devicesSeq) self.devicesSeq = seq;
    const BOOL okFlag = [json isKindOfClass:[NSDictionary class]] &&
        (json[@"ok"] == nil || [json[@"ok"] boolValue]);
    if (okFlag && [json[@"devices"] isKindOfClass:[NSArray class]]) {
        self.devices = json[@"devices"];
    } else if (!self.devices) {
        self.devices = @[];
    }
    [self populateDevicePopups];
    [self syncOutputControls];
    [self refreshTrackCard];
    [self refreshChain];
    [self reloadRates];
}

- (void)reloadRates {
    const NSUInteger seq = ++self.ratesSeq;
    NSString *bk = [self str:@"backend" def:@""];
    NSString *url = nil;
    if ([bk isEqualToString:@"upnp"]) {
        NSString *upnpDev = [self str:@"upnpdev" def:@""];
        url = upnpDev.length
            ? [NSString stringWithFormat:@"/api/rates?backend=upnp&upnpdev=%@", RLPEnc(upnpDev)]
            : @"/api/rates?backend=upnp";
    } else {
        NSString *dev = [self str:@"device" def:@""];
        url = dev.length ? [NSString stringWithFormat:@"/api/rates?device=%@", RLPEnc(dev)] : @"/api/rates";
    }
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:url completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_ || seq != self_.ratesSeq) return;
        NSArray *rs = [json[@"rates"] isKindOfClass:[NSArray class]] ? json[@"rates"] : @[];
        self_.rates = rs;
        [self_.ratePopup removeAllItems];
        [self_.ratePopup addItemWithTitle:RLPTr(@"自动（设备最高）")];
        [[self_.ratePopup lastItem] setRepresentedObject:@"max"];
        [self_.ratePopup addItemWithTitle:RLPTr(@"跟随源")];
        [[self_.ratePopup lastItem] setRepresentedObject:@"follow"];
        [self_.ratePopup addItemWithTitle:RLPTr(@"源采样率")];
        [[self_.ratePopup lastItem] setRepresentedObject:@"src"];
        for (id r in rs) {
            if (![r isKindOfClass:[NSNumber class]]) continue;
            [self_.ratePopup addItemWithTitle:[NSString stringWithFormat:@"%@ Hz", r]];
            [[self_.ratePopup lastItem] setRepresentedObject:[(NSNumber *)r stringValue]];
        }
        [self_ selectPopup:self_.ratePopup settingKey:@"rate" defaultValue:@"max"];
    }];
}

- (void)reloadSettings {
    const NSUInteger seq = ++self.settingsSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/settings" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        NSDictionary *kv = [json[@"kv"] isKindOfClass:[NSDictionary class]] ? json[@"kv"] : @{};
        [self_ applySettingsPayload:kv forSeq:seq];
    }];
}

- (NSDictionary *)currentDeviceDict {
    NSString *cur = [self str:@"device" def:@""];
    for (NSDictionary *d in self.devices) {
        if (!cur.length && [d[@"default"] boolValue]) return d;
        if (cur.length && [d[@"id"] isEqualToString:cur]) return d;
    }
    return nil;
}

- (void)syncOutputControls {
    NSString *bk = [self currentEffectiveBackend];
    const BOOL isUpnp = [bk isEqualToString:@"upnp"];
    NSArray *vals = @[@"coreaudio", @"coreaudio-shared", @"upnp"];
    NSInteger bi = [vals indexOfObject:bk];
    const NSInteger selIdx = (bi == NSNotFound ? 0 : bi);
    [self.backendPopup selectItemAtIndex:selIdx];
    if (self.topBackendSeg && selIdx >= 0 && selIdx < self.topBackendSeg.segmentCount) {
        self.topBackendSeg.selectedSegment = selIdx;
    }
    const NSControlStateValue hogState = [[self str:@"hogexcl" def:@"1"] isEqualToString:@"1"]
        ? NSControlStateValueOn : NSControlStateValueOff;
    const BOOL hogEn = [bk isEqualToString:@"coreaudio"];
    self.hogCheck.state = hogState;
    self.hogCheck.enabled = hogEn;
    if (self.topHogCheck) {
        self.topHogCheck.state = hogState;
        self.topHogCheck.enabled = hogEn;
    }

    if (isUpnp) {
        if (self.devicePopupWidthConstraint) self.devicePopupWidthConstraint.active = NO;
        if (self.devicePopup) self.devicePopup.hidden = YES;
        if (self.upnpWrap) self.upnpWrap.hidden = NO;
        if (self.upnpWrapWidthConstraint) self.upnpWrapWidthConstraint.active = YES;
        [self populateUpnpPopups];
        [self refreshUpnpStatusText];
    } else {
        if (self.upnpWrapWidthConstraint) self.upnpWrapWidthConstraint.active = NO;
        if (self.upnpWrap) self.upnpWrap.hidden = YES;
        if (self.devicePopup) self.devicePopup.hidden = NO;
        if (self.devicePopupWidthConstraint) self.devicePopupWidthConstraint.active = YES;
        [self populateDevicePopups];
    }
    if (self.topDeviceLabel) {
        self.topDeviceLabel.stringValue = isUpnp ? RLPTr(@"目标渲染器") : RLPTr(@"输出设备");
    }
    if (self.topDeviceRefreshBtn) {
        self.topDeviceRefreshBtn.toolTip = isUpnp ? RLPTr(@"重新发现") : RLPTr(@"刷新列表");
    }
}

- (void)reloadStatus {
    if (self.statusInFlight) return;
    self.statusInFlight = YES;
    const NSUInteger seq = ++self.statusSeq;
    __weak __typeof__(self) weakSelf = self;
    [[RLPCoreClient shared] getJSON:@"/api/status" completion:^(NSDictionary * _Nullable json) {
        __typeof__(self) self_ = weakSelf;
        if (!self_) return;
        if (seq == self_.statusSeq) self_.statusInFlight = NO;
        if (self_.viewDisappeared) return;
        [self_ applyStatusPayload:json ?: @{} forSeq:seq];
    }];
}

- (void)refreshChain {
    RLPTheme *t = [RLPTheme current];
    NSDictionary *s = self.settings ?: @{};
    NSDictionary *st = self.status ?: @{};
    // 未播放时后端仍会带 inRate=0（不是缺字段）⟹ 必须把 0 当成「无数据」，
    // 否则「源」节点显示成 **"0 Hz / — bit"**，看起来像采样率真的坏成了 0。
    // （离屏截图实测：空闲工作台左侧第一格就是这串，容易被读成故障。）
    NSString *fs = nil;
    if ([st[@"inRate"] isKindOfClass:[NSNumber class]]) {
        const double fsHz = [st[@"inRate"] doubleValue];
        if (fsHz > 0.0) fs = [NSString stringWithFormat:@"%g", fsHz];
    }
    NSString *bits = nil;
    if ([st[@"bits"] isKindOfClass:[NSNumber class]] && [st[@"bits"] intValue] > 0) {
        bits = [st[@"bits"] stringValue];
    } else {
        bits = [self str:@"bits" def:@"—"];
    }
    const NSInteger dsdRate = RLPParseDsdRate(s[@"dsd"]);
    const BOOL dsd = dsdRate > 0;
    NSString *activeFilter = RLPWorkbenchActivePlaybackFilter(s, st, RLPTr(@"默认"));
    NSDictionary *activeMeta = nil;
    for (NSDictionary *it in self.filters) {
        if ([it[@"name"] isKindOfClass:[NSString class]] && [it[@"name"] isEqualToString:activeFilter]) {
            activeMeta = it;
            break;
        }
    }
    const unsigned long long stActualTaps = [st[@"actualTaps"] respondsToSelector:@selector(unsignedLongLongValue)]
        ? [st[@"actualTaps"] unsignedLongLongValue]
        : ([st[@"taps"] respondsToSelector:@selector(unsignedLongLongValue)] ? [st[@"taps"] unsignedLongLongValue] : 0ULL);
    const NSInteger stPerPhase = [st[@"tapsPerPhase"] respondsToSelector:@selector(integerValue)] ? [st[@"tapsPerPhase"] integerValue] : 0;
    const NSInteger stNominalTaps = [st[@"nominalTaps"] respondsToSelector:@selector(integerValue)] ? [st[@"nominalTaps"] integerValue] : 0;
    const BOOL hasStTwoStage = [st[@"twoStage"] respondsToSelector:@selector(boolValue)];
    const BOOL stTwoStage = hasStTwoStage && [st[@"twoStage"] boolValue];
    NSString *resampleVal = [NSString stringWithFormat:@"%@ · %@", [self str:@"rate" def:@"follow"], activeFilter];
    NSString *resampleTip = nil;
    if (stActualTaps > 0) {
        NSString *stageStr = hasStTwoStage ? (stTwoStage ? @" · 两段式" : @" · 单段") : @"";
        resampleVal = [NSString stringWithFormat:@"%@%@ · 标称 %ld / 每相 %ld / 实际 %llu taps",
                       resampleVal, stageStr, (long)stNominalTaps, (long)stPerPhase, stActualTaps];
        resampleTip = [NSString stringWithFormat:@"标称预算 %ld · 每相 %ld · 实际原型总抽头 %llu%@",
                       (long)stNominalTaps, (long)stPerPhase, stActualTaps, stageStr];
    } else if (activeMeta) {
        id metaNom = activeMeta[@"nominalTaps"] ?: (activeMeta[@"taps"] ?: @0);
        const NSInteger metaTpi = [activeMeta[@"tapsPerInput"] respondsToSelector:@selector(integerValue)] ? [activeMeta[@"tapsPerInput"] integerValue] : 0;
        const BOOL meta2s = [activeMeta[@"twoStage"] respondsToSelector:@selector(boolValue)] && [activeMeta[@"twoStage"] boolValue];
        NSString *stageStr = meta2s ? @" · 两段式" : @"";
        resampleVal = metaTpi > 0
            ? [NSString stringWithFormat:@"%@%@ · 标称 %@ / %ld每输入", resampleVal, stageStr, metaNom, (long)metaTpi]
            : [NSString stringWithFormat:@"%@%@ · 标称 %@ taps", resampleVal, stageStr, metaNom];
        resampleTip = metaTpi > 0
            ? [NSString stringWithFormat:@"预设标称 %@ · 每输入地板 %ld（实际总抽头按每相 T×L 展开）", metaNom, (long)metaTpi]
            : [NSString stringWithFormat:@"预设标称预算 %@（实际抽头随目标采样率规划）", metaNom];
    }
    NSString *extEq = [self str:@"eq" def:@""];
    const BOOL hasExtEq = extEq.length && ![extEq isEqualToString:@"0"];
    NSString *eqText = hasExtEq
        ? [NSString stringWithFormat:@"%@ · %@", self.peqBypassed ? RLPTr(@"PEQ 旁路") : RLPTr(@"PEQ 开"), extEq.lastPathComponent]
        : (self.peqBypassed ? RLPTr(@"旁路") : RLPTr(@"开"));
    NSDictionary *vals = @{
        @"src": fs ? [NSString stringWithFormat:@"%@ Hz / %@ bit", fs, bits] : (dsd ? @"DSD" : @"—"),
        @"resample": resampleVal,
        @"eq": eqText,
        @"ir": [self str:@"ir" def:@"0"],
        @"shaper": dsd ? @"none (DoP)" : [self str:@"shaper" def:@"auto"],
        @"sdm": dsd ? [NSString stringWithFormat:@"DSD%ld · %@%@", (long)dsdRate,
                       [self str:@"modfamily" def:@"ec"], [self str:@"modorder" def:@"7"]] : @"—",
        @"out": ({
            NSString *bk = [self currentEffectiveBackend];
            NSString *outVal = nil;
            if ([bk isEqualToString:@"upnp"]) {
                NSString *sel = self.upnpDevicePopup.titleOfSelectedItem;
                if (!sel.length) {
                    NSString *saved = [self str:@"upnpdev" def:@""];
                    sel = saved.length ? saved : RLPTr(@"未选择网络播放器");
                }
                outVal = [NSString stringWithFormat:@"%@ · %@", bk, sel];
            } else {
                const BOOL hogCfg = [[self str:@"hogexcl" def:@"1"] isEqualToString:@"1"];
                NSString *fbWhy = [st[@"fallbackWhy"] isKindOfClass:[NSString class]] ? st[@"fallbackWhy"] : @"";
                const BOOL hogKnownFalse = [st[@"hogAcquired"] respondsToSelector:@selector(boolValue)] && ![st[@"hogAcquired"] boolValue];
                const BOOL hogFallback = (fbWhy.length > 0) || hogKnownFalse;
                NSString *hogSuffix = hogCfg ? (hogFallback ? RLPTr(@" · Hog（已回退）") : @" · Hog") : @"";
                outVal = [NSString stringWithFormat:@"%@%@", bk, hogSuffix];
            }
            outVal;
        }),
    };
    for (NSString *key in self.chainNodes) {
        NSView *node = self.chainNodes[key];
        NSString *why = RLPChainNodeDisabledReason(key, s);
        const BOOL applies = (why == nil);
        self.chainValues[key].stringValue = vals[key] ?: @"—";
        self.chainValues[key].textColor = applies ? t.text : t.mut;
        node.layer.borderColor = applies ? t.line.CGColor : t.line2.CGColor;
        node.alphaValue = applies ? 1.0 : 0.55;
        NSButton *hit = self.chainHits[key];
        NSString *okTip = ([key isEqualToString:@"resample"] && resampleTip.length) ? resampleTip : RLPTr(@"点击看当前值");
        if (hit) { hit.enabled = applies; hit.toolTip = applies ? okTip : why; }
        self.chainValues[key].toolTip = applies ? okTip : why;
        for (NSView *sub in node.subviews) {
            if ([sub.identifier isEqualToString:[NSString stringWithFormat:@"wb.why.%@", key]]) {
                NSTextField *wtf = (NSTextField *)sub;
                wtf.stringValue = why ?: @"";
                wtf.textColor = t.mut2;    // 主题切换后仍保持「中性说明」色，不回到告警色
            }
        }
    }
    NSString *stage = [st[@"filter"] isKindOfClass:[NSString class]] ? st[@"filter"] : nil;
    if (dsd && stage.length) {
        self.pipelineStageLine.stringValue = [NSString stringWithFormat:@"%@%@ · %@%@",
            RLPTr(@"管线阶段："), stage, RLPTr(@"你选的滤波："), activeFilter];
        self.pipelineStageLine.hidden = NO;
    } else {
        self.pipelineStageLine.stringValue = @"";
        self.pipelineStageLine.hidden = YES;
    }

    NSString *bp = [st[@"bitPerfect"] isKindOfClass:[NSString class]] ? st[@"bitPerfect"] : nil;
    NSString *why = [st[@"bitPerfectWhy"] isKindOfClass:[NSString class]] ? st[@"bitPerfectWhy"] : nil;
    if (bp.length) {
        self.bpLine.stringValue = [NSString stringWithFormat:@"bit-perfect: %@%@", bp, why.length ? [@" · " stringByAppendingString:why] : @""];
        self.bpLine.textColor = [bp isEqualToString:@"yes"] ? t.ok : t.mut;
    } else {
        self.bpLine.stringValue = RLPTr(@"信号链：源 → 重采样 → EQ → 卷积 → 抖动 → 调制 → 输出（点节点可改）");
        self.bpLine.textColor = t.mut;
    }
}

#pragma mark - 视图辅助与主题

- (NSView *)cardWithIdentifier:(NSString *)ident {
    RLPTheme *t = [RLPTheme current];
    NSView *c = [[NSView alloc] initWithFrame:NSZeroRect];
    c.identifier = ident;
    c.wantsLayer = YES;
    c.layer.cornerRadius = t.rMd;
    c.layer.backgroundColor = t.bg2.CGColor;
    c.layer.borderWidth = 1;
    c.layer.borderColor = t.line.CGColor;
    c.translatesAutoresizingMaskIntoConstraints = NO;
    return c;
}

- (NSTextField *)sectionTitle:(NSString *)text {
    NSTextField *l = RLPLabel(text, [NSFont systemFontOfSize:14 weight:NSFontWeightSemibold], [RLPTheme current].text);
    l.translatesAutoresizingMaskIntoConstraints = NO;
    return l;
}

- (NSTextField *)inlineLabel:(NSString *)text {
    NSTextField *l = RLPLabel(text, [RLPTheme current].small, [RLPTheme current].mut);
    l.translatesAutoresizingMaskIntoConstraints = NO;
    return l;
}

- (void)addFullWidth:(NSView *)v toStack:(NSStackView *)target height:(CGFloat)h {
    [target addArrangedSubview:v];
    NSMutableArray *cs = [NSMutableArray array];
    CGFloat pad = (target == self.stack) ? -40.0 : 0.0;
    [cs addObject:[v.widthAnchor constraintEqualToAnchor:target.widthAnchor constant:pad]];
    if (h > 0) [cs addObject:[v.heightAnchor constraintEqualToConstant:h]];
    [NSLayoutConstraint activateConstraints:cs];
}

- (void)applyLanguage {
    self.pageTitle = RLPTr(@"专业工作台");
    if (!self.isViewLoaded) return;
    [self.popover close];
    for (void (^upd)(void) in self.langUpdaters) upd();
    if (self.ratePopup.numberOfItems > 0) {
        id ro = [self.ratePopup itemAtIndex:0].representedObject;
        if (!ro || ([ro isKindOfClass:[NSString class]] && ([(NSString *)ro isEqualToString:@"0"] || [(NSString *)ro length] == 0))) {
            [self.ratePopup itemAtIndex:0].title = RLPTr(@"跟随源");
        }
    }
    [self populateDevicePopups];
    [self populateUpnpPopups];
    [self refreshUpnpStatusText];
    if (self.eqExtLabel) {
        NSString *extEq = [self str:@"eq" def:@""];
        self.eqExtLabel.stringValue = (extEq.length && ![extEq isEqualToString:@"0"])
            ? [NSString stringWithFormat:@"%@%@", RLPTr(@"外部 EQ："), extEq.lastPathComponent]
            : RLPTr(@"外部 EQ：未加载");
    }
    if (self.trackCoverPlaceholderImage) {
        self.trackCoverPlaceholderImage.accessibilityDescription = RLPTr(@"封面");
    }
    [self refreshTrackCard];
    [self refreshChain];
    [self refreshAB];
    [self refreshProfileStatus];
    [self syncQuickEqControls];
    [self rebuildFilterControls];
    [self syncOutputControls];
    if (self.monitorRowsStack) {
        for (NSView *sub in [self.monitorRowsStack.arrangedSubviews copy]) {
            [self.monitorRowsStack removeArrangedSubview:sub];
            [sub removeFromSuperview];
        }
        [self.monitorValueLabels removeAllObjects];
    }
    [self refreshMonitor];
    [self.eqView applyLanguage];
    if (self.profileTable) {
        NSIndexSet *sel = self.profileTable.selectedRowIndexes;
        [self.profileTable reloadData];
        if (sel.count > 0) [self.profileTable selectRowIndexes:sel byExtendingSelection:NO];
    }
}

- (void)applyTheme {
    [super applyTheme];
    if (!self.isViewLoaded) return;
    RLPTheme *t = [RLPTheme current];
    // 主题切换后这两处必须跟着走，否则浅色→深色时它们仍停在旧主题的色值上
    // （monCueNote 是中性说明 → mut2；filterOverrideLabel 由 refreshChain 每轮重设）。
    if (self.monCueNote) self.monCueNote.textColor = t.mut2;
    for (NSView *card in @[self.rackPCM ?: [NSView new], self.rackDSD ?: [NSView new], self.rackOutput ?: [NSView new]]) {
        card.layer.backgroundColor = t.bg2.CGColor;
        card.layer.borderColor = t.line.CGColor;
    }
    for (NSView *v in self.stack.arrangedSubviews) {
        if (v.wantsLayer && v.layer.cornerRadius > 0) {
            const BOOL isHero = [v.identifier isEqualToString:@"wb.trackcard"];
            v.layer.cornerRadius = isHero ? t.rLg : t.rMd;
            v.layer.backgroundColor = (isHero ? t.card : t.bg2).CGColor;
            v.layer.borderColor = (isHero ? t.hairline : t.line).CGColor;
        }
    }
    if (self.trackPlayBtn) {
        self.trackPlayBtn.layer.backgroundColor = t.accent.CGColor;
        self.trackPlayBtn.layer.cornerRadius = t.rSm;
    }
    for (NSStackView *panel in @[self.panelAB ?: [NSStackView new], self.panelEQ ?: [NSStackView new], self.panelMonitor ?: [NSStackView new]]) {
        for (NSView *v in panel.arrangedSubviews) {
            if (v.wantsLayer && v.layer.cornerRadius > 0) {
                v.layer.backgroundColor = t.bg2.CGColor;
                v.layer.borderColor = t.line.CGColor;
            }
        }
    }
    if (self.sigSummaryBox) {
        self.sigSummaryBox.layer.backgroundColor = t.card.CGColor;
        self.sigSummaryBox.layer.borderColor = t.hairline.CGColor;
    }
    for (NSString *k in self.chainNodes) self.chainNodes[k].layer.backgroundColor = t.card.CGColor;
    for (NSTextField *l in self.headerLabels) {
        l.textColor = (l.tag == 1) ? t.mut : ((l.tag == 2) ? t.text2 : t.text);
    }
    self.headerTitle.textColor = t.hero;
    self.trackTitle.textColor = t.hero;
    if (self.topDeviceBar) {
        self.topDeviceBar.layer.backgroundColor = t.cardAlt.CGColor;
        self.topDeviceBar.layer.borderColor = t.hairline.CGColor;
    }
    if (self.topDeviceRefreshBtn) {
        self.topDeviceRefreshBtn.contentTintColor = t.text;
    }
    if (self.upnpScanBtn) {
        self.upnpScanBtn.contentTintColor = t.text;
    }
    if (self.upnpLabel) {
        self.upnpLabel.textColor = t.mut;
    }
    if (self.upnpStatusLabel) {
        self.upnpStatusLabel.textColor = t.mut;
    }
    if (self.trackCover) {
        self.trackCover.layer.backgroundColor = t.cardAlt.CGColor;
        self.trackCover.layer.borderColor = t.line.CGColor;
        self.trackCover.contentTintColor = t.mut;
    }
    if (self.trackCoverPlaceholder) {
        self.trackCoverPlaceholder.contentTintColor = t.mut;
    }
    [self selectStudioTab:self.activeTab ?: @"ab"];
    [self.eqView applyTheme];
    [self refreshChain];
    [self refreshTrackCard];
    [self refreshAB];
    [self refreshMonitor];
    if (self.profileStatus) self.profileStatus.textColor = t.mut;
    if (self.profileTable) [self.profileTable reloadData];
}

@end
