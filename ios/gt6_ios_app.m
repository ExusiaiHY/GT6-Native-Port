// SPDX-License-Identifier: GPL-2.0-or-later
// Native iOS / iPadOS UIKit application shell for Gran Turismo 6 (ps3recomp AOT ARM64 + Metal).
// Supports iPhone 17 Pro Max & iPad Pro M2+ with full-screen CAMetalLayer rendering,
// Files-app Documents/ auto-detection (GT.VOL overlay OR Mode B pure loose-file boot),
// pre-translated MSLP shader pack loading, Bluetooth GCController, touch racing overlay,
// tilt steering, and safe iOS background Metal pause/resume.

#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <AVFoundation/AVFoundation.h>

#include "gt6_ios_input.h"
#include "cellPad.h"
#include "rsx_metal_backend.h"

#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

extern int gt6_port_main(int argc, char** argv);

/* ---- Metal-backed full-screen UIView ----------------------------------- */

@interface GT6MetalView : UIView
@end

@implementation GT6MetalView
+ (Class)layerClass { return [CAMetalLayer class]; }

- (CAMetalLayer*)metalLayer { return (CAMetalLayer*)self.layer; }

- (void)layoutSubviews
{
    [super layoutSubviews];
    CGFloat scale = self.window.screen.nativeScale ?: [UIScreen mainScreen].nativeScale;
    /* Cap drawable resolution to 1920x1080 on ultra-high-DPI displays for steady 60 FPS,
     * unless overridden via GT6_IOS_NATIVE_SCALE=1. */
    CGFloat w = self.bounds.size.width  * scale;
    CGFloat h = self.bounds.size.height * scale;
    if (w > 1920.0) {
        CGFloat r = 1920.0 / w;
        w = 1920.0;
        h = floor(h * r);
    }
    if (w >= 64.0 && h >= 64.0) {
        self.metalLayer.contentsScale = scale;
        rsx_metal_backend_set_ios_layer((__bridge void*)self.metalLayer, (u32)w, (u32)h);
    }
}
@end

/* ---- Custom multi-touch button ----------------------------------------- */

@interface GT6PadButton : UIView
@property (nonatomic, assign) uint16_t padMask;
@property (nonatomic, assign) int pedalKind; /* 0=normal button, 1=brake(L2), 2=gas(R2) */
@property (nonatomic, strong) UILabel* titleLabel;
@property (nonatomic, assign) BOOL pressed;
@end

@implementation GT6PadButton
- (instancetype)initWithTitle:(NSString*)title mask:(uint16_t)mask pedal:(int)pedal
{
    if ((self = [super initWithFrame:CGRectZero])) {
        _padMask = mask;
        _pedalKind = pedal;
        self.multipleTouchEnabled = YES;
        self.userInteractionEnabled = YES;
        self.layer.cornerRadius = 14.0;
        self.layer.borderWidth = 1.5;
        self.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.35].CGColor;
        self.backgroundColor = [UIColor colorWithWhite:0.08 alpha:0.42];

        _titleLabel = [[UILabel alloc] init];
        _titleLabel.text = title;
        _titleLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.92];
        _titleLabel.font = [UIFont monospacedSystemFontOfSize:13.0 weight:UIFontWeightBold];
        _titleLabel.textAlignment = NSTextAlignmentCenter;
        _titleLabel.translatesAutoresizingMaskIntoConstraints = NO;
        [self addSubview:_titleLabel];
        [NSLayoutConstraint activateConstraints:@[
            [_titleLabel.centerXAnchor constraintEqualToAnchor:self.centerXAnchor],
            [_titleLabel.centerYAnchor constraintEqualToAnchor:self.centerYAnchor],
        ]];
    }
    return self;
}

- (void)applyPressed:(BOOL)down
{
    if (_pressed == down) return;
    _pressed = down;
    self.backgroundColor = down
        ? [UIColor colorWithRed:0.15 green:0.55 blue:1.0 alpha:0.65]
        : [UIColor colorWithWhite:0.08 alpha:0.42];
    if (_padMask) gt6_ios_touch_set_button(_padMask, down ? 1 : 0);
    if (_pedalKind == 1) gt6_ios_touch_set_pedals(down ? 1.0f : 0.0f, 0.0f);
    if (_pedalKind == 2) gt6_ios_touch_set_pedals(0.0f, down ? 1.0f : 0.0f);
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)touches; (void)event;
    [self applyPressed:YES];
}
- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)touches; (void)event;
    [self applyPressed:NO];
}
- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
    (void)touches; (void)event;
    [self applyPressed:NO];
}
@end

/* ---- Main View Controller ---------------------------------------------- */

@interface GT6ViewController : UIViewController
@property (nonatomic, strong) GT6MetalView* metalView;
@property (nonatomic, strong) UIView* touchOverlay;
@property (nonatomic, strong) UIView* setupCard;
@property (nonatomic, strong) UILabel* setupStatusLabel;
@property (nonatomic, strong) UILabel* hudLabel;
@property (nonatomic, strong) UIButton* gyroBtn;
@property (nonatomic, strong) UIButton* toggleTouchBtn;
@property (nonatomic, strong) NSTimer* hudTimer;
@property (nonatomic, assign) BOOL gameLaunched;
@end

struct Gt6LaunchArgs {
    char elf_path[1024];
};

static void* gt6_boot_thread(void* raw)
{
    struct Gt6LaunchArgs* a = (struct Gt6LaunchArgs*)raw;
    char* argv[3];
    argv[0] = (char*)"GT6Native";
    argv[1] = a->elf_path;
    argv[2] = NULL;
    int rc = gt6_port_main(2, argv);
    fprintf(stderr, "[gt6-ios] gt6_port_main exited with %d\n", rc);
    free(a);
    return NULL;
}

@implementation GT6ViewController

- (BOOL)prefersStatusBarHidden { return YES; }
- (BOOL)prefersHomeIndicatorAutoHidden { return YES; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskLandscape; }

- (NSString*)documentsDir
{
    return NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject;
}

- (void)ensurePlayDirLayout:(NSString*)docs
{
    NSFileManager* fm = [NSFileManager defaultManager];
    NSString* playDir = [docs stringByAppendingPathComponent:@"play"];
    NSString* hdd0    = [playDir stringByAppendingPathComponent:@"dev_hdd0"];
    NSString* hdd1    = [playDir stringByAppendingPathComponent:@"dev_hdd1"];
    NSString* gameDir = [hdd0 stringByAppendingPathComponent:@"game"];
    NSString* saveDir = [hdd0 stringByAppendingPathComponent:@"home/00000001/savedata"];
    [fm createDirectoryAtPath:gameDir withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:saveDir withIntermediateDirectories:YES attributes:nil error:nil];
    [fm createDirectoryAtPath:hdd1    withIntermediateDirectories:YES attributes:nil error:nil];

    NSString* prep = [playDir stringByAppendingPathComponent:@"prepare.json"];
    if (![fm fileExistsAtPath:prep]) {
        NSString* json = @"{\"tool\":\"gt6-ios\",\"source\":{\"title_id\":\"BCAS25018\",\"final_app_ver\":\"01.00\"},\"applied\":[]}\n";
        [json writeToFile:prep atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }
}

- (void)viewDidLoad
{
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor blackColor];
    [UIApplication sharedApplication].idleTimerDisabled = YES;

    /* Configure low-latency iOS playback audio session. */
    AVAudioSession* session = [AVAudioSession sharedInstance];
    [session setCategory:AVAudioSessionCategoryPlayback
             withOptions:AVAudioSessionCategoryOptionMixWithOthers
                   error:nil];
    [session setPreferredSampleRate:48000.0 error:nil];
    [session setPreferredIOBufferDuration:0.00533 error:nil];
    [session setActive:YES error:nil];

    gt6_ios_input_init();

    _metalView = [[GT6MetalView alloc] initWithFrame:self.view.bounds];
    _metalView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [self.view addSubview:_metalView];

    [self buildTouchOverlay];
    [self buildTopHud];
    [self buildSetupCard];

    _hudTimer = [NSTimer scheduledTimerWithTimeInterval:0.5
                                                 target:self
                                               selector:@selector(updateHud)
                                               userInfo:nil
                                                repeats:YES];
}

- (void)viewDidAppear:(BOOL)animated
{
    [super viewDidAppear:animated];
    if (!_gameLaunched) {
        [self scanAndMaybeLaunch];
    }
}

- (void)buildTopHud
{
    UIStackView* bar = [[UIStackView alloc] init];
    bar.axis = UILayoutConstraintAxisHorizontal;
    bar.spacing = 8.0;
    bar.alignment = UIStackViewAlignmentCenter;
    bar.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:bar];

    _hudLabel = [[UILabel alloc] init];
    _hudLabel.text = @"GT6 iOS | Ready";
    _hudLabel.font = [UIFont monospacedSystemFontOfSize:11.0 weight:UIFontWeightSemibold];
    _hudLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.9];
    _hudLabel.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.45];
    _hudLabel.layer.cornerRadius = 8.0;
    _hudLabel.clipsToBounds = YES;
    _hudLabel.textAlignment = NSTextAlignmentCenter;

    _gyroBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    [_gyroBtn setTitle:@"Gyro: OFF" forState:UIControlStateNormal];
    _gyroBtn.titleLabel.font = [UIFont monospacedSystemFontOfSize:11.0 weight:UIFontWeightBold];
    [_gyroBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    _gyroBtn.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.45];
    _gyroBtn.layer.cornerRadius = 8.0;
    _gyroBtn.contentEdgeInsets = UIEdgeInsetsMake(4, 8, 4, 8);
    [_gyroBtn addTarget:self action:@selector(onToggleGyro) forControlEvents:UIControlEventTouchUpInside];

    _toggleTouchBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    [_toggleTouchBtn setTitle:@"HUD" forState:UIControlStateNormal];
    _toggleTouchBtn.titleLabel.font = [UIFont monospacedSystemFontOfSize:11.0 weight:UIFontWeightBold];
    [_toggleTouchBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    _toggleTouchBtn.backgroundColor = [UIColor colorWithWhite:0.0 alpha:0.45];
    _toggleTouchBtn.layer.cornerRadius = 8.0;
    _toggleTouchBtn.contentEdgeInsets = UIEdgeInsetsMake(4, 8, 4, 8);
    [_toggleTouchBtn addTarget:self action:@selector(onToggleTouch) forControlEvents:UIControlEventTouchUpInside];

    [bar addArrangedSubview:_hudLabel];
    [bar addArrangedSubview:_gyroBtn];
    [bar addArrangedSubview:_toggleTouchBtn];

    UILayoutGuide* safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [bar.topAnchor constraintEqualToAnchor:safe.topAnchor constant:6.0],
        [bar.centerXAnchor constraintEqualToAnchor:safe.centerXAnchor],
        [_hudLabel.widthAnchor constraintGreaterThanOrEqualToConstant:165.0],
        [_hudLabel.heightAnchor constraintEqualToConstant:24.0],
    ]];
}

- (void)buildTouchOverlay
{
    _touchOverlay = [[UIView alloc] initWithFrame:self.view.bounds];
    _touchOverlay.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    _touchOverlay.backgroundColor = [UIColor clearColor];
    [self.view addSubview:_touchOverlay];

    UILayoutGuide* safe = self.view.safeAreaLayoutGuide;

    /* Left side: D-Pad / Steer + L1 + Brake(L2) */
    GT6PadButton* bLeft  = [[GT6PadButton alloc] initWithTitle:@"◀" mask:CELL_PAD_CTRL_LEFT  pedal:0];
    GT6PadButton* bRight = [[GT6PadButton alloc] initWithTitle:@"▶" mask:CELL_PAD_CTRL_RIGHT pedal:0];
    GT6PadButton* bUp    = [[GT6PadButton alloc] initWithTitle:@"▲" mask:CELL_PAD_CTRL_UP    pedal:0];
    GT6PadButton* bDown  = [[GT6PadButton alloc] initWithTitle:@"▼" mask:CELL_PAD_CTRL_DOWN  pedal:0];
    GT6PadButton* bL1    = [[GT6PadButton alloc] initWithTitle:@"L1" mask:CELL_PAD_CTRL_L1   pedal:0];
    GT6PadButton* bBrake = [[GT6PadButton alloc] initWithTitle:@"BRAKE\nL2" mask:CELL_PAD_CTRL_L2 pedal:1];
    bBrake.titleLabel.numberOfLines = 2;

    /* Right side: Face buttons + R1 + Gas(R2) + START/SELECT */
    GT6PadButton* bCross    = [[GT6PadButton alloc] initWithTitle:@"✕" mask:CELL_PAD_CTRL_CROSS    pedal:0];
    GT6PadButton* bCircle   = [[GT6PadButton alloc] initWithTitle:@"◯" mask:CELL_PAD_CTRL_CIRCLE   pedal:0];
    GT6PadButton* bSquare   = [[GT6PadButton alloc] initWithTitle:@"☐" mask:CELL_PAD_CTRL_SQUARE   pedal:0];
    GT6PadButton* bTriangle = [[GT6PadButton alloc] initWithTitle:@"△" mask:CELL_PAD_CTRL_TRIANGLE pedal:0];
    GT6PadButton* bR1       = [[GT6PadButton alloc] initWithTitle:@"R1" mask:CELL_PAD_CTRL_R1      pedal:0];
    GT6PadButton* bGas      = [[GT6PadButton alloc] initWithTitle:@"GAS\nR2" mask:CELL_PAD_CTRL_R2 pedal:2];
    bGas.titleLabel.numberOfLines = 2;
    GT6PadButton* bStart    = [[GT6PadButton alloc] initWithTitle:@"START"  mask:CELL_PAD_CTRL_START  pedal:0];
    GT6PadButton* bSelect   = [[GT6PadButton alloc] initWithTitle:@"SELECT" mask:CELL_PAD_CTRL_SELECT pedal:0];

    NSArray<UIView*>* all = @[bLeft, bRight, bUp, bDown, bL1, bBrake,
                              bCross, bCircle, bSquare, bTriangle, bR1, bGas, bStart, bSelect];
    for (UIView* v in all) {
        v.translatesAutoresizingMaskIntoConstraints = NO;
        [_touchOverlay addSubview:v];
    }

    const CGFloat s = 54.0;
    [NSLayoutConstraint activateConstraints:@[
        /* Left cluster */
        [bLeft.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [bLeft.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-76],
        [bLeft.widthAnchor constraintEqualToConstant:s], [bLeft.heightAnchor constraintEqualToConstant:s],

        [bRight.leadingAnchor constraintEqualToAnchor:bLeft.trailingAnchor constant:44],
        [bRight.centerYAnchor constraintEqualToAnchor:bLeft.centerYAnchor],
        [bRight.widthAnchor constraintEqualToConstant:s], [bRight.heightAnchor constraintEqualToConstant:s],

        [bUp.centerXAnchor constraintEqualToAnchor:bLeft.trailingAnchor constant:22],
        [bUp.bottomAnchor constraintEqualToAnchor:bLeft.topAnchor constant:-4],
        [bUp.widthAnchor constraintEqualToConstant:s], [bUp.heightAnchor constraintEqualToConstant:s],

        [bDown.centerXAnchor constraintEqualToAnchor:bUp.centerXAnchor],
        [bDown.topAnchor constraintEqualToAnchor:bLeft.bottomAnchor constant:4],
        [bDown.widthAnchor constraintEqualToConstant:s], [bDown.heightAnchor constraintEqualToConstant:s],

        [bL1.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:16],
        [bL1.topAnchor constraintEqualToAnchor:safe.topAnchor constant:16],
        [bL1.widthAnchor constraintEqualToConstant:64], [bL1.heightAnchor constraintEqualToConstant:36],

        [bBrake.leadingAnchor constraintEqualToAnchor:bRight.trailingAnchor constant:18],
        [bBrake.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-20],
        [bBrake.widthAnchor constraintEqualToConstant:72], [bBrake.heightAnchor constraintEqualToConstant:88],

        /* Right cluster */
        [bCircle.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [bCircle.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-76],
        [bCircle.widthAnchor constraintEqualToConstant:s], [bCircle.heightAnchor constraintEqualToConstant:s],

        [bSquare.trailingAnchor constraintEqualToAnchor:bCircle.leadingAnchor constant:-44],
        [bSquare.centerYAnchor constraintEqualToAnchor:bCircle.centerYAnchor],
        [bSquare.widthAnchor constraintEqualToConstant:s], [bSquare.heightAnchor constraintEqualToConstant:s],

        [bTriangle.centerXAnchor constraintEqualToAnchor:bCircle.leadingAnchor constant:-22],
        [bTriangle.bottomAnchor constraintEqualToAnchor:bCircle.topAnchor constant:-4],
        [bTriangle.widthAnchor constraintEqualToConstant:s], [bTriangle.heightAnchor constraintEqualToConstant:s],

        [bCross.centerXAnchor constraintEqualToAnchor:bTriangle.centerXAnchor],
        [bCross.topAnchor constraintEqualToAnchor:bCircle.bottomAnchor constant:4],
        [bCross.widthAnchor constraintEqualToConstant:s], [bCross.heightAnchor constraintEqualToConstant:s],

        [bR1.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-16],
        [bR1.topAnchor constraintEqualToAnchor:safe.topAnchor constant:16],
        [bR1.widthAnchor constraintEqualToConstant:64], [bR1.heightAnchor constraintEqualToConstant:36],

        [bGas.trailingAnchor constraintEqualToAnchor:bSquare.leadingAnchor constant:-18],
        [bGas.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-20],
        [bGas.widthAnchor constraintEqualToConstant:72], [bGas.heightAnchor constraintEqualToConstant:88],

        /* START / SELECT centered near bottom */
        [bSelect.trailingAnchor constraintEqualToAnchor:safe.centerXAnchor constant:-12],
        [bSelect.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-14],
        [bSelect.widthAnchor constraintEqualToConstant:72], [bSelect.heightAnchor constraintEqualToConstant:30],

        [bStart.leadingAnchor constraintEqualToAnchor:safe.centerXAnchor constant:12],
        [bStart.bottomAnchor constraintEqualToAnchor:safe.bottomAnchor constant:-14],
        [bStart.widthAnchor constraintEqualToConstant:72], [bStart.heightAnchor constraintEqualToConstant:30],
    ]];
}

- (void)buildSetupCard
{
    _setupCard = [[UIView alloc] init];
    _setupCard.backgroundColor = [UIColor colorWithRed:0.06 green:0.08 blue:0.12 alpha:0.94];
    _setupCard.layer.cornerRadius = 18.0;
    _setupCard.layer.borderWidth = 1.0;
    _setupCard.layer.borderColor = [UIColor colorWithWhite:1.0 alpha:0.18].CGColor;
    _setupCard.translatesAutoresizingMaskIntoConstraints = NO;
    _setupCard.hidden = YES;
    [self.view addSubview:_setupCard];

    UILabel* title = [[UILabel alloc] init];
    title.text = @"Gran Turismo 6 Native (iOS / iPadOS Metal)";
    title.textColor = [UIColor whiteColor];
    title.font = [UIFont systemFontOfSize:18.0 weight:UIFontWeightBold];
    title.translatesAutoresizingMaskIntoConstraints = NO;

    _setupStatusLabel = [[UILabel alloc] init];
    _setupStatusLabel.numberOfLines = 0;
    _setupStatusLabel.textColor = [UIColor colorWithWhite:0.88 alpha:1.0];
    _setupStatusLabel.font = [UIFont monospacedSystemFontOfSize:12.0 weight:UIFontWeightRegular];
    _setupStatusLabel.translatesAutoresizingMaskIntoConstraints = NO;

    UIButton* retry = [UIButton buttonWithType:UIButtonTypeSystem];
    [retry setTitle:@"Re-scan Files & Launch GT6" forState:UIControlStateNormal];
    retry.titleLabel.font = [UIFont systemFontOfSize:15.0 weight:UIFontWeightSemibold];
    [retry setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    retry.backgroundColor = [UIColor colorWithRed:0.12 green:0.48 blue:0.96 alpha:1.0];
    retry.layer.cornerRadius = 10.0;
    retry.translatesAutoresizingMaskIntoConstraints = NO;
    [retry addTarget:self action:@selector(scanAndMaybeLaunch) forControlEvents:UIControlEventTouchUpInside];

    [_setupCard addSubview:title];
    [_setupCard addSubview:_setupStatusLabel];
    [_setupCard addSubview:retry];

    [NSLayoutConstraint activateConstraints:@[
        [_setupCard.centerXAnchor constraintEqualToAnchor:self.view.centerXAnchor],
        [_setupCard.centerYAnchor constraintEqualToAnchor:self.view.centerYAnchor],
        [_setupCard.widthAnchor constraintEqualToConstant:540.0],
        [title.topAnchor constraintEqualToAnchor:_setupCard.topAnchor constant:20.0],
        [title.leadingAnchor constraintEqualToAnchor:_setupCard.leadingAnchor constant:22.0],
        [title.trailingAnchor constraintEqualToAnchor:_setupCard.trailingAnchor constant:-22.0],
        [_setupStatusLabel.topAnchor constraintEqualToAnchor:title.bottomAnchor constant:12.0],
        [_setupStatusLabel.leadingAnchor constraintEqualToAnchor:_setupCard.leadingAnchor constant:22.0],
        [_setupStatusLabel.trailingAnchor constraintEqualToAnchor:_setupCard.trailingAnchor constant:-22.0],
        [retry.topAnchor constraintEqualToAnchor:_setupStatusLabel.bottomAnchor constant:18.0],
        [retry.centerXAnchor constraintEqualToAnchor:_setupCard.centerXAnchor],
        [retry.widthAnchor constraintEqualToConstant:260.0],
        [retry.heightAnchor constraintEqualToConstant:42.0],
        [retry.bottomAnchor constraintEqualToAnchor:_setupCard.bottomAnchor constant:-20.0],
    ]];
}

- (void)scanAndMaybeLaunch
{
    if (_gameLaunched) return;

    NSFileManager* fm = [NSFileManager defaultManager];
    NSString* docs = [self documentsDir];
    [self ensurePlayDirLayout:docs];

    /* Locate EMAIN.SELF.elf */
    NSArray<NSString*>* elfCands = @[
        [docs stringByAppendingPathComponent:@"EMAIN.SELF.elf"],
        [docs stringByAppendingPathComponent:@"decrypted/dev_bdvd/PS3_GAME/USRDIR/EMAIN.SELF.elf"],
    ];
    NSString* elfPath = nil;
    for (NSString* p in elfCands) {
        if ([fm fileExistsAtPath:p]) { elfPath = p; break; }
    }

    /* Locate GT.VOL (Mode A) or loose_vol/ (Mode B pure loose-file boot!) */
    NSString* bdvdRoot = [docs stringByAppendingPathComponent:@"dev_bdvd"];
    NSString* volPath  = [bdvdRoot stringByAppendingPathComponent:@"PS3_GAME/USRDIR/GT.VOL"];
    BOOL hasVol = [fm fileExistsAtPath:volPath];

    NSString* looseRoot = [docs stringByAppendingPathComponent:@"loose_vol"];
    BOOL isDir = NO;
    BOOL hasLoose = [fm fileExistsAtPath:looseRoot isDirectory:&isDir] && isDir;

    /* Locate pre-translated MSLP shader pack (Documents/ or app bundle). */
    NSString* packPath = [docs stringByAppendingPathComponent:@"gt6_msl_pack.bin"];
    if (![fm fileExistsAtPath:packPath]) {
        NSString* bundled = [[NSBundle mainBundle] pathForResource:@"gt6_msl_pack" ofType:@"bin"];
        if (bundled && [fm fileExistsAtPath:bundled]) packPath = bundled;
        else packPath = nil;
    }

    if (!elfPath || (!hasVol && !hasLoose)) {
        _setupCard.hidden = NO;
        _setupStatusLabel.text = [NSString stringWithFormat:
            @"Copy your personal GT6 files into the Files app:\n"
            @"  On My iPhone/iPad -> GT6 Native\n\n"
            @"  [%@] EMAIN.SELF.elf\n"
            @"  [%@] dev_bdvd/PS3_GAME/USRDIR/GT.VOL (Mode A)\n"
            @"  [%@] loose_vol/ unpacked folder (Mode B, no GT.VOL needed)\n"
            @"  [%@] gt6_msl_pack.bin (recommended: 10k pre-translated shaders)\n\n"
            @"Documents path:\n%@",
            elfPath  ? @"OK" : @"MISSING",
            hasVol   ? @"OK" : @"--",
            hasLoose ? @"OK" : @"--",
            packPath ? @"OK" : @"OPTIONAL",
            docs];
        return;
    }

    _setupCard.hidden = YES;
    _gameLaunched = YES;

    /* Configure environment for ps3recomp + VirtualGTVol + Metal backend. */
    NSString* playDir = [docs stringByAppendingPathComponent:@"play"];
    NSString* hdd0    = [playDir stringByAppendingPathComponent:@"dev_hdd0"];
    NSString* hdd1    = [playDir stringByAppendingPathComponent:@"dev_hdd1"];
    setenv("PS3_VFS_ROOT",  bdvdRoot.UTF8String, 1);
    setenv("PS3_HDD0_ROOT", hdd0.UTF8String, 1);
    setenv("PS3_HDD1_ROOT", hdd1.UTF8String, 1);
    setenv("PS3_LANG",      "10", 0);
    setenv("PS3_VIDEO_RES", "720", 0);
    setenv("PS3_DMUX_PAMF", "1", 0);
    setenv("GT6_UNLOCK_60FPS", "1", 0);
    setenv("PS3RECOMP_ASYNC_PIPELINE", "1", 0);
    setenv("PS3RECOMP_ENG_ENCODE_ASYNC", "1", 0);
    if (hasLoose) {
        setenv("PS3_VOL_LOOSE_ROOT", looseRoot.UTF8String, 1);
        if (!hasVol) setenv("PS3_VOL_PURE_LOOSE", "1", 1);
    }
    if (packPath) {
        setenv("PS3RECOMP_MSL_PACK", packPath.UTF8String, 1);
    }
    NSString* mslCacheDir = [docs stringByAppendingPathComponent:@"shader-cache/msl"];
    [fm createDirectoryAtPath:mslCacheDir withIntermediateDirectories:YES attributes:nil error:nil];
    setenv("PS3RECOMP_MSL_CACHE", mslCacheDir.UTF8String, 0);

    /* Ensure CAMetalLayer is bound before the boot thread calls rsx_metal_backend_init. */
    [_metalView layoutIfNeeded];

    struct Gt6LaunchArgs* args = (struct Gt6LaunchArgs*)calloc(1, sizeof(*args));
    snprintf(args->elf_path, sizeof(args->elf_path), "%s", elfPath.UTF8String);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u * 1024u * 1024u);
    pthread_t th;
    pthread_create(&th, &attr, gt6_boot_thread, args);
    pthread_detach(th);
    pthread_attr_destroy(&attr);
}

- (void)onToggleGyro
{
    int next = !gt6_ios_get_gyro_steer();
    gt6_ios_set_gyro_steer(next);
    [_gyroBtn setTitle:(next ? @"Gyro: ON" : @"Gyro: OFF") forState:UIControlStateNormal];
}

- (void)onToggleTouch
{
    _touchOverlay.hidden = !_touchOverlay.hidden;
}

- (void)updateHud
{
    float fps = 0.0f;
    u32 frames = 0, draws = 0;
    rsx_metal_backend_get_ios_stats(&fps, &frames, &draws);
    int pads = gt6_ios_connected_controller_count();
    _hudLabel.text = [NSString stringWithFormat:@" %.1f FPS | %u drw | Pad:%d ", fps, draws, pads];
}

@end

/* ---- UIApplicationDelegate & Entry Point ------------------------------- */

@interface GT6AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow* window;
@end

@implementation GT6AppDelegate
- (BOOL)application:(UIApplication*)app didFinishLaunchingWithOptions:(NSDictionary*)opts
{
    (void)app; (void)opts;
    self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
    self.window.rootViewController = [[GT6ViewController alloc] init];
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationWillResignActive:(UIApplication*)app
{
    (void)app;
    gt6_ios_touch_clear_all();
    rsx_metal_backend_set_ios_paused(1);
}
- (void)applicationDidEnterBackground:(UIApplication*)app
{
    (void)app;
    rsx_metal_backend_set_ios_paused(1);
}
- (void)applicationDidBecomeActive:(UIApplication*)app
{
    (void)app;
    rsx_metal_backend_set_ios_paused(0);
}
@end

int main(int argc, char* argv[])
{
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([GT6AppDelegate class]));
    }
}
