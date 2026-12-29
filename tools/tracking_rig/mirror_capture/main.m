// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Developer tool (macOS): one guided run of the mirror pattern camera
 *         calibration with this computer's own screen and built-in camera.
 *
 * Draws the marker pattern full screen, watches it in a hand-held mirror
 * through the built-in camera, says how to turn the mirror, writes an
 * observation file (docs/specs/runtime/tracking-provider-discovery.md, "Mirror
 * pattern calibration") and solves it.
 *
 * The camera rules, all enforced here:
 *   - only a camera built into this computer; never a phone, an external or a
 *     virtual one, never a microphone;
 *   - never for a display that tracks its viewer itself;
 *   - on only after the person presses Space, with a note on the screen all the
 *     time, and off on Esc, when done, on any error, when the window loses the
 *     keyboard, and after a time limit;
 *   - pictures stay in memory: only marker corners are written. There is no
 *     option to keep a picture.
 *
 * --dry-run sends rendered pictures the same way instead and opens no camera.
 */

#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#import <ColorSync/ColorSync.h>
#import <QuartzCore/QuartzCore.h>

#include "mirror_render.h"

#include "math/m_mirror_guide.h"
#include "math/m_mirror_marker.h"
#include "math/m_mirror_pose.h"
#include "util/u_mirror_observations.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIN_MARKERS_ON_SCREEN 15
#define MAX_SECONDS 600
#define SOLVE_MIN_VIEWS 8

/*
 *
 * Which camera, which display. Plain decisions on plain facts, so --self-test
 * can check them.
 *
 */

struct camera_facts
{
	bool type_built_in; //!< AVFoundation's type is the built-in wide angle camera
	bool continuity;    //!< A phone or tablet used as a camera
	int32_t transport;  //!< 'bltn' for a camera inside the computer
	bool suspended;     //!< Lid closed
	bool has_video;
	const char *model;
};

//! NULL = this camera may be used; else why not.
static const char *
camera_refusal(const struct camera_facts *c)
{
	if (c->continuity || strstr(c->model, "iPhone") != NULL || strstr(c->model, "iPad") != NULL) {
		return "it is a phone or tablet";
	}
	if (!c->type_built_in || c->transport != 'bltn') {
		return "it is not built into this computer";
	}
	if (!c->has_video) {
		return "it gives no video";
	}
	if (c->suspended) {
		return "it is switched off (lid closed?)";
	}
	return NULL;
}

/*!
 * May this display's camera be used? Only when the display does not track its
 * viewer itself. @p source and @p policy come from `displayxr-cli status
 * --json`; anything unknown is a no.
 */
static const char *
display_refusal(const char *source, const char *policy)
{
	if (source == NULL || source[0] == '\0') {
		return "DisplayXR does not say who tracks the viewer on this screen";
	}
	if (policy == NULL || strcmp(policy, "EXTERNAL_OK") != 0) {
		return "this display looks after its viewer itself, so its camera is off "
		       "limits";
	}
	if (strncmp(source, "provider:", 9) == 0 || strcmp(source, "nominal") == 0) {
		return NULL;
	}
	return "this display tracks its viewer itself, so its camera is off limits";
}

//! Does the panel's size in millimetres fit its pixels? A mode that hides the
//! notch strip does not.
static bool
shape_fits(int w_px, int h_px, double w_mm, double h_mm)
{
	if (w_px <= 0 || h_px <= 0 || !(w_mm > 50) || !(h_mm > 50)) {
		return false;
	}
	return fabs((w_mm / w_px) / (h_mm / h_px) - 1.0) < 0.015;
}

/*
 *
 * One run.
 *
 */

enum phase
{
	PHASE_READY,
	PHASE_WATCHING,
	PHASE_SOLVING,
	PHASE_OVER,
};

//! What the window shows. Copied to the main thread.
struct shown
{
	enum phase phase;
	struct m_mirror_guide_status st;
	int image_w, image_h;
	struct m_mirror_marker_frame markers;
	char line[2][240]; //!< Result or error, in PHASE_OVER; line[0] is a note
	                   //!< while watching
};

struct run
{
	// Fixed before the start.
	int screen_px[2];
	double screen_m[2];
	bool ruler; //!< The size was corrected with a ruler
	double square_measured_mm;
	char screen_key[U_MIRROR_OBSERVATIONS_KEY_MAX];
	char camera_key[U_MIRROR_OBSERVATIONS_KEY_MAX];
	struct m_mirror_marker_layout layout;
	double square_mm;
	const char *out_dir;
	bool synthetic;

	// Written by whoever feeds the pictures, before each one.
	enum m_mirror_pose_focus focus;
	enum m_mirror_pose_framing framing;

	// Only on the feeding thread.
	enum phase phase;
	int width, height;
	struct m_mirror_marker_detector *detector;
	struct m_mirror_guide guide;
	struct m_mirror_marker_frame markers;
	struct m_mirror_guide_status st;
	int solves;
	char note[240];
	char over[2][240];
	int exit_code;
	char file[1024];
};

static void
run_note(struct run *r, const char *text)
{
	snprintf(r->note, sizeof(r->note), "%s", text);
}

static void
run_over(struct run *r, int code, const char *a, const char *b)
{
	r->phase = PHASE_OVER;
	r->exit_code = code;
	snprintf(r->over[0], sizeof(r->over[0]), "%s", a);
	snprintf(r->over[1], sizeof(r->over[1]), "%s", b);
}

static void
run_snapshot(const struct run *r, struct shown *s)
{
	memset(s, 0, sizeof(*s));
	s->phase = r->phase;
	s->st = r->st;
	s->image_w = r->width;
	s->image_h = r->height;
	s->markers = r->markers;
	snprintf(s->line[0], sizeof(s->line[0]), "%s", r->phase == PHASE_OVER ? r->over[0] : r->note);
	snprintf(s->line[1], sizeof(s->line[1]), "%s", r->phase == PHASE_OVER ? r->over[1] : "");
}

static struct u_mirror_observations *
run_observations(const struct run *r)
{
	struct u_mirror_observations *o = calloc(1, sizeof(*o));
	if (o == NULL) {
		return NULL;
	}
	snprintf(o->camera_key, sizeof(o->camera_key), "%s", r->camera_key);
	snprintf(o->screen, sizeof(o->screen), "%s", r->screen_key);
	snprintf(o->setup, sizeof(o->setup), "hand-mirror");
	snprintf(o->size_source, sizeof(o->size_source), r->ruler ? "ruler" : "reported");
	snprintf(o->mode, sizeof(o->mode), "%dx%d", r->width, r->height);
	o->synthetic = r->synthetic;
	o->pixel_width = r->screen_px[0];
	o->pixel_height = r->screen_px[1];
	o->width_m = r->screen_m[0];
	o->height_m = r->screen_m[1];
	o->stream_width = r->width;
	o->stream_height = r->height;
	o->has_ruler_measured = r->ruler;
	o->ruler_measured_mm = r->square_measured_mm;
	o->input.mirror = M_MIRROR_POSE_MIRROR_GLASS; // the start page asks for one
	o->input.focus = r->focus;
	o->input.framing = r->framing;
	o->input.marker_count = r->layout.count;
	memcpy(o->input.pattern, r->guide.config.pattern, sizeof(o->input.pattern[0]) * (size_t)r->layout.count);
	m_mirror_guide_fill_views(&r->guide, &o->input);
	return o;
}

/*!
 * Writes the file, then reads @p o back from what was written: the file is what
 * gets solved. False when it could not.
 */
static bool
run_write(struct run *r, struct u_mirror_observations *o)
{
	int64_t when[M_MIRROR_POSE_MAX_VIEWS];
	for (int i = 0; i < r->guide.view_count; i++) {
		when[i] = r->guide.views[i].capture_ns;
	}
	char *text = u_mirror_observations_format(o, when, 0.0, "tools/tracking_rig/mirror_capture");
	if (text == NULL) {
		return false;
	}
	if (r->file[0] == '\0') {
		const time_t now = time(NULL);
		struct tm tm;
		char stamp[32];
		localtime_r(&now, &tm);
		strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
		snprintf(r->file, sizeof(r->file), "%s/mirror%s-%s.json", r->out_dir, r->synthetic ? "-dry-run" : "",
		         stamp);
	}
	FILE *f = fopen(r->file, "wb");
	bool ok = f != NULL && fputs(text, f) >= 0;
	ok = f != NULL && fclose(f) == 0 && ok;
	char why[200];
	ok = ok && u_mirror_observations_parse(text, o, why, sizeof(why));
	free(text);
	return ok;
}

static void
print_result(const struct run *r, const struct m_mirror_pose_result *s, bool ok)
{
	const double up = (s->t_m[1] - r->screen_m[1] / 2) * 1e3, side = s->t_m[0] * 1e3;
	printf("\nRESULT: %s\n", ok ? "good" : "not good enough, do not use it");
	if (!ok) {
		printf("  Why: %s\n", s->reason);
	}
	if (s->solved) {
		printf(
		    "  The camera sits %.1f mm %s the top edge of the picture area, "
		    "%.1f mm %s of its middle,\n",
		    fabs(up), up >= 0 ? "above" : "below", fabs(side), side >= 0 ? "right" : "left");
		printf("  %.1f mm %s the glass, turned %.1f deg %s and %.1f deg to the %s.\n", fabs(s->t_m[2] * 1e3),
		       s->t_m[2] >= 0 ? "in front of" : "behind", fabs(s->pitch_deg), s->pitch_deg >= 0 ? "down" : "up",
		       fabs(s->yaw_deg), s->yaw_deg >= 0 ? "right" : "left");
		printf(
		    "  It moves by this much when views are left out: %.1f, %.1f, %.1f "
		    "mm (across, up, depth).\n",
		    s->spread_t_m[0] * 1e3, s->spread_t_m[1] * 1e3, s->spread_t_m[2] * 1e3);
		printf(
		    "  Depth is the weakest of the three: it can be off by several "
		    "millimetres more than that.\n");
		printf(
		    "  Focal length %.0f px at %dx%d (%.1f deg across), fit %.2f px, %d "
		    "views used.\n",
		    s->fx, r->width, r->height, s->hfov_deg, s->rms_px, s->used_count);
		if (!s->looks_built_in) {
			printf(
			    "  This does not look like a built-in camera: check the size of a "
			    "square with a ruler.\n");
		}
	}
	printf(
	    "  Ruler check: each square should measure %.1f mm along its outer "
	    "edge.%s\n",
	    r->square_mm, r->ruler ? "" : " If not, run again with --square-mm <what you measured>.");
	if (r->file[0] != '\0') {
		printf("  File: %s\n", r->file);
		printf(
		    "  All numbers: displayxr-cli tracking calibrate mirror solve --in "
		    "'%s'\n",
		    r->file);
	}
	fflush(stdout);
}

/*!
 * Enough views, or out of time: save and solve. Goes back to watching when the
 * solver wants more and there is time for it.
 */
static void
run_solve(struct run *r, bool last_chance)
{
	r->phase = PHASE_SOLVING;
	r->solves++;
	struct u_mirror_observations *o = run_observations(r);
	struct m_mirror_pose_result *s = calloc(1, sizeof(*s));
	if (o == NULL || s == NULL || !run_write(r, o)) {
		free(o);
		free(s);
		run_over(r, 1, "Could not write the file.", "Nothing was kept.");
		return;
	}
	const bool ok = m_mirror_pose_solve(&o->input, NULL, s);
	const bool more_helps = s->status != M_MIRROR_POSE_ERROR_CONDITIONS &&
	                        !(s->reject_flags & (M_MIRROR_POSE_GATE_FOCUS | M_MIRROR_POSE_GATE_FRAMING));
	if (!ok && more_helps && !last_chance && r->solves < 5 && m_mirror_guide_extend(&r->guide, 3)) {
		if (s->solved && s->fx > 0.4 * r->width && s->fx < 3.0 * r->width) {
			m_mirror_guide_set_focal(&r->guide, s->fx);
		}
		printf("Not sure enough yet (%s) Asking for 3 more views.\n", s->reason);
		run_note(r, "A few more views are needed");
		r->phase = PHASE_WATCHING;
	} else {
		char a[240], b[240];
		const double up = (s->t_m[1] - r->screen_m[1] / 2) * 1e3;
		if (ok) {
			snprintf(a, sizeof(a),
			         "Done. The camera sits %.0f mm %s the top edge, turned "
			         "%.1f\u00b0 %s.",
			         fabs(up), up >= 0 ? "above" : "below", fabs(s->pitch_deg),
			         s->pitch_deg >= 0 ? "down" : "up");
		} else {
			snprintf(a, sizeof(a), "Not good enough. Please do it again.");
		}
		snprintf(b, sizeof(b), "%s%sEach square should measure %.1f mm. Press any key to close.",
		         ok ? "" : s->reason, ok ? "" : " ", r->square_mm);
		run_over(r, ok ? 0 : 2, a, b);
		print_result(r, s, ok);
	}
	free(o);
	free(s);
}

//! One picture, from the camera or rendered. The picture is not kept.
static void
run_picture(struct run *r, const uint8_t *grey, int width, int height, int stride, int64_t capture_ns)
{
	if (r->phase != PHASE_WATCHING) {
		return;
	}
	if (r->detector == NULL) {
		r->width = width;
		r->height = height;
		r->detector = m_mirror_marker_detector_create(width, height);
		struct m_mirror_guide_config c;
		m_mirror_guide_config_init(&c, &r->layout, r->screen_px, r->screen_m, width, height);
		m_mirror_guide_init(&r->guide, &c);
		if (r->detector == NULL) {
			run_over(r, 1, "The camera's picture has a size this tool cannot use.", "");
			return;
		}
	}
	if (width != r->width || height != r->height) {
		run_over(r, 1, "The camera changed its picture size during the run.",
		         "Close other programs that use the camera and start again.");
		return;
	}
	m_mirror_marker_detect(r->detector, grey, width, height, stride, &r->markers);
	const int before = r->st.accepted;
	m_mirror_guide_push(&r->guide, &r->markers, capture_ns, &r->st);
	if (r->st.state == M_MIRROR_GUIDE_ACCEPTED) {
		r->note[0] = '\0';
		if (r->st.accepted > before) {
			printf("View %d of %d: tilt %.0f deg, %.0f cm away, %d squares\n", r->st.accepted, r->st.target,
			       r->st.tilt_deg, r->st.distance_m * 100, r->markers.count);
			fflush(stdout);
		}
		if (r->st.done || r->st.accepted >= r->guide.config.max_views) {
			run_solve(r, r->st.accepted >= r->guide.config.max_views);
		}
	}
}

static void
run_time_is_up(struct run *r)
{
	if (r->phase != PHASE_WATCHING) {
		return;
	}
	if (r->detector != NULL && r->guide.view_count >= SOLVE_MIN_VIEWS) {
		run_solve(r, true);
		return;
	}
	run_over(r, 1, "Time is up: too few views. The camera is off.", "Press any key to close, then start again.");
}

/*
 *
 * The display.
 *
 */

static NSScreen *
built_in_screen(void)
{
	for (NSScreen *s in NSScreen.screens) {
		const CGDirectDisplayID id = [s.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
		if (CGDisplayIsBuiltin(id) && !CGDisplayIsInMirrorSet(id)) {
			return s;
		}
	}
	return nil;
}

static NSString *
display_uuid(CGDirectDisplayID id)
{
	CFUUIDRef u = CGDisplayCreateUUIDFromDisplayID(id);
	if (u == NULL) {
		return @"";
	}
	NSString *s = CFBridgingRelease(CFUUIDCreateString(NULL, u));
	CFRelease(u);
	return s;
}

//! `displayxr-cli status --json`, or nil.
static NSDictionary *
cli_status(NSString *cli)
{
	NSTask *t = [[NSTask alloc] init];
	NSPipe *out = [NSPipe pipe];
	t.executableURL = [NSURL fileURLWithPath:cli];
	t.arguments = @[ @"status", @"--json" ];
	t.standardOutput = out;
	t.standardError = NSFileHandle.fileHandleWithNullDevice;
	t.standardInput = NSFileHandle.fileHandleWithNullDevice;
	if (![t launchAndReturnError:nil]) {
		return nil;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * (int64_t)NSEC_PER_SEC),
	               dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		         if (t.running) {
			         [t terminate];
		         }
	               });
	NSData *d = [out.fileHandleForReading readDataToEndOfFile];
	[t waitUntilExit];
	// Log lines may come before the object.
	const NSRange brace = [d rangeOfData:[@"{" dataUsingEncoding:NSUTF8StringEncoding]
	                             options:0
	                               range:NSMakeRange(0, d.length)];
	if (brace.location == NSNotFound) {
		return nil;
	}
	id o = [NSJSONSerialization
	    JSONObjectWithData:[d subdataWithRange:NSMakeRange(brace.location, d.length - brace.location)]
	               options:0
	                 error:nil];
	return [o isKindOfClass:NSDictionary.class] ? o : nil;
}

static id
as(id o, Class c)
{
	return [o isKindOfClass:c] ? o : nil;
}

/*!
 * Ask the runtime who tracks the viewer on this screen. Fills the run's screen
 * key. NULL = go ahead.
 */
static const char *
ask_about_display(NSString *cli, CGDirectDisplayID id, struct run *r)
{
	NSString *own = [NSProcessInfo.processInfo.arguments[0] stringByResolvingSymlinksInPath];
	NSString *beside = [own.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"displayxr-cli"];
	NSArray<NSString *> *tries = cli != nil ? @[ cli ] : @[ @"/usr/local/bin/displayxr-cli", beside ];
	NSString *uuid = display_uuid(id);
	for (NSString *path in tries) {
		if (![NSFileManager.defaultManager isExecutableFileAtPath:path]) {
			continue;
		}
		for (NSDictionary *s in as(cli_status(path)[@"screens"], NSArray.class)) {
			if (as(s, NSDictionary.class) == nil ||
			    ![as(s[@"device_name"], NSString.class) isEqualToString:uuid]) {
				continue;
			}
			NSDictionary *e = as(s[@"eye_tracking"], NSDictionary.class);
			NSString *source = as(e[@"viewer_source"], NSString.class);
			NSString *policy = as(e[@"viewer_policy"], NSString.class);
			NSString *key = as(s[@"key"], NSString.class);
			if (key != nil) {
				snprintf(r->screen_key, sizeof(r->screen_key), "%s", key.UTF8String);
			}
			if (source != nil) {
				return display_refusal(source.UTF8String, policy.UTF8String);
			}
		}
	}
	return "could not ask displayxr-cli who tracks the viewer on this screen "
	       "(use --cli <path>)";
}

/*
 *
 * The camera.
 *
 */

@interface MirrorCamera : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic) struct run *run;
@property(nonatomic, copy) void (^afterPicture)(void);
@property(nonatomic, copy) void (^failed)(NSString *why);
@property(atomic) CFTimeInterval lastPicture;
- (NSString *)startOnQueue:(dispatch_queue_t)queue; // nil = running, else why not
- (void)stop;
- (NSString *)effectInTheWay; // nil = none
@end

@implementation MirrorCamera {
	AVCaptureSession *_session;
	AVCaptureDevice *_device;
	AVCaptureVideoDataOutput *_output;
	dispatch_queue_t _queue;
	BOOL _lockFocus;    // The camera can focus and can be told not to
	int _focusPictures; // Pictures since the lock was asked for; 0 = not asked
	                    // yet
}

+ (AVCaptureDevice *)builtInCamera
{
	AVCaptureDeviceDiscoverySession *found = [AVCaptureDeviceDiscoverySession
	    discoverySessionWithDeviceTypes:@[ AVCaptureDeviceTypeBuiltInWideAngleCamera ]
	                          mediaType:AVMediaTypeVideo
	                           position:AVCaptureDevicePositionUnspecified];
	for (AVCaptureDevice *d in found.devices) {
		struct camera_facts f = {
		    .type_built_in = [d.deviceType isEqualToString:AVCaptureDeviceTypeBuiltInWideAngleCamera],
		    .transport = d.transportType,
		    .suspended = d.suspended,
		    .has_video = [d hasMediaType:AVMediaTypeVideo],
		    .model = d.modelID.UTF8String ?: "",
		};
		if (@available(macOS 13.0, *)) {
			f.continuity = d.continuityCamera;
		}
		const char *why = camera_refusal(&f);
		if (why == NULL) {
			return d;
		}
		printf("Not using the camera '%s': %s.\n", d.localizedName.UTF8String, why);
	}
	return nil;
}

//! The largest 16:9 picture at 24 or more a second, the shape viewer tracking uses; else the largest.
static AVCaptureDeviceFormat *
largest_format(AVCaptureDevice *d)
{
	AVCaptureDeviceFormat *best = nil;
	int64_t most = 0;
	for (AVCaptureDeviceFormat *f in d.formats) {
		const CMVideoDimensions v = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
		double fps = 0;
		for (AVFrameRateRange *r in f.videoSupportedFrameRateRanges) {
			fps = MAX(fps, r.maxFrameRate);
		}
		const bool wide = v.width * 9 == v.height * 16;
		const int64_t score = (int64_t)v.width * v.height + (wide ? (int64_t)1 << 32 : 0);
		if (fps >= 24 && v.width <= 4096 && v.height <= 4096 && score > most) {
			most = score;
			best = f;
		}
	}
	return best;
}

- (NSString *)effectInTheWay
{
	AVCaptureDevice *d = _device;
	if (@available(macOS 12.3, *)) {
		if (d.centerStageActive ||
		    (d.activeFormat.centerStageSupported && AVCaptureDevice.centerStageEnabled)) {
			return @"Center Stage is on. Turn it off in the menu bar's video menu, "
			       @"then start again.";
		}
	}
	if (@available(macOS 12.0, *)) {
		if (d.portraitEffectActive) {
			return @"The Portrait effect is on. Turn it off in the menu bar's video "
			       @"menu, then start again.";
		}
	}
	if (@available(macOS 13.0, *)) {
		if (d.studioLightActive) {
			return @"Studio Light is on. Turn it off in the menu bar's video menu, "
			       @"then start again.";
		}
	}
	// macOS 15; asked by name so that an older SDK can build this.
	if ([d respondsToSelector:NSSelectorFromString(@"isBackgroundReplacementActive")] &&
	    [[d valueForKey:@"backgroundReplacementActive"] boolValue]) {
		return @"A video background is on. Turn it off in the menu bar's video menu, then start again.";
	}
	return nil;
}

- (NSString *)startOnQueue:(dispatch_queue_t)queue
{
	_queue = queue;
	_device = [MirrorCamera builtInCamera];
	if (_device == nil) {
		return @"No built-in camera to use.";
	}
	if (@available(macOS 12.3, *)) {
		// For this program only. Whether it worked is looked at below, and again all the time.
		AVCaptureDevice.centerStageControlMode = AVCaptureCenterStageControlModeApp;
		AVCaptureDevice.centerStageEnabled = NO;
	}
	snprintf(_run->camera_key, sizeof(_run->camera_key), "%s", _device.uniqueID.UTF8String);
	AVCaptureDeviceFormat *format = largest_format(_device);
	if (format == nil) {
		return @"The built-in camera has no usable picture size.";
	}

	// Focus: what cannot be known is written down as unknown.
	const BOOL focuses = [_device isFocusModeSupported:AVCaptureFocusModeAutoFocus] ||
	                     [_device isFocusModeSupported:AVCaptureFocusModeContinuousAutoFocus];
	_lockFocus = focuses && [_device isFocusModeSupported:AVCaptureFocusModeLocked];
	if (focuses && !_lockFocus) {
		return @"This camera refocuses by itself and cannot be told not to. The "
		       @"result would be wrong.";
	}
	_focusPictures = 0;
	_run->focus = M_MIRROR_POSE_FOCUS_UNKNOWN;

	NSError *e = nil;
	AVCaptureDeviceInput *in = [AVCaptureDeviceInput deviceInputWithDevice:_device error:&e];
	if (in == nil) {
		return [NSString stringWithFormat:@"The camera cannot be opened: %@", e.localizedDescription];
	}
	_output = [[AVCaptureVideoDataOutput alloc] init];
	_output.alwaysDiscardsLateVideoFrames = YES;
	const CMVideoDimensions v = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
	_output.videoSettings = @{
		(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
		(id)kCVPixelBufferWidthKey : @(v.width),
		(id)kCVPixelBufferHeightKey : @(v.height),
	};
	[_output setSampleBufferDelegate:self queue:queue];

	_session = [[AVCaptureSession alloc] init];
	[_session beginConfiguration];
	if (![_session canAddInput:in]) {
		[_session commitConfiguration];
		return @"The camera is not available.";
	}
	[_session addInput:in];
	if (![_session canAddOutput:_output]) {
		[_session commitConfiguration];
		return @"The camera's pictures are not available.";
	}
	[_session addOutput:_output];
	AVCaptureConnection *c = [_output connectionWithMediaType:AVMediaTypeVideo];
	if (c.supportsVideoMirroring) {
		c.automaticallyAdjustsVideoMirroring = NO;
		c.videoMirrored = NO; // as the sensor sees it
	}
	[_session commitConfiguration];

	NSNotificationCenter *n = NSNotificationCenter.defaultCenter;
	[n addObserver:self selector:@selector(broken:) name:AVCaptureSessionRuntimeErrorNotification object:_session];
	[n addObserver:self
	      selector:@selector(broken:)
	          name:AVCaptureSessionWasInterruptedNotification
	        object:_session];
	[n addObserver:self selector:@selector(gone:) name:AVCaptureDeviceWasDisconnectedNotification object:_device];

	// Keep the lock over the start: otherwise the session picks its own picture
	// size.
	if (![_device lockForConfiguration:&e]) {
		return
		    [NSString stringWithFormat:@"The camera is in use by another program: %@", e.localizedDescription];
	}
	_device.activeFormat = format;
	NSString *effect = [self effectInTheWay];
	if (effect == nil) {
		_run->framing = M_MIRROR_POSE_FRAMING_UNKNOWN;
		if (@available(macOS 12.3, *)) {
			_run->framing = M_MIRROR_POSE_FRAMING_OFF; // and looked at again all the time
		}
		self.lastPicture = CACurrentMediaTime();
		[_session startRunning];
	}
	[_device unlockForConfiguration];
	return effect != nil         ? effect
	       : !_session.isRunning ? @"The camera did not start. Is it in use, or not allowed?"
	                             : nil;
}

- (void)stop
{
	[NSNotificationCenter.defaultCenter removeObserver:self];
	[_output setSampleBufferDelegate:nil queue:NULL];
	[_session stopRunning];
	if (_queue != nil) {
		dispatch_sync(_queue, ^{
		              }); // the picture being worked on, if any, is done
	}
	for (AVCaptureInput *i in _session.inputs) {
		[_session removeInput:i];
	}
	_session = nil;
	_output = nil;
	if (_lockFocus && _focusPictures > 0 && [_device lockForConfiguration:nil]) {
		// Leave the camera as others expect it.
		if ([_device isFocusModeSupported:AVCaptureFocusModeContinuousAutoFocus]) {
			_device.focusMode = AVCaptureFocusModeContinuousAutoFocus;
		}
		[_device unlockForConfiguration];
	}
	_device = nil;
}

- (void)broken:(NSNotification *)n
{
	NSError *e = n.userInfo[AVCaptureSessionErrorKey];
	NSString *why =
	    [NSString stringWithFormat:@"The camera stopped%@%@", e ? @": " : @"", e.localizedDescription ?: @""];
	dispatch_async(dispatch_get_main_queue(), ^{
	  self.failed(why);
	});
}

- (void)gone:(NSNotification *)n
{
	(void)n;
	dispatch_async(dispatch_get_main_queue(), ^{
	  self.failed(@"The camera is gone.");
	});
}

/*!
 * One focal length for the whole run: let the camera focus until it sees the
 * screen, hold it there, and only then take views. True = go on.
 */
- (BOOL)focusHeld
{
	if (!_lockFocus) {
		return YES;
	}
	if (_focusPictures == 0) {
		if (_run->markers.count < 6 || _device.adjustingFocus) {
			return NO;
		}
		if ([_device lockForConfiguration:nil]) {
			_device.focusMode = AVCaptureFocusModeLocked;
			[_device unlockForConfiguration];
			_focusPictures = 1;
		}
		return NO;
	}
	if (_focusPictures < 10) {
		_focusPictures++;
		return NO;
	}
	const BOOL held = _device.focusMode == AVCaptureFocusModeLocked;
	_run->focus = held ? M_MIRROR_POSE_FOCUS_LOCKED : M_MIRROR_POSE_FOCUS_AUTO;
	if (!held) {
		dispatch_async(dispatch_get_main_queue(), ^{
		  self.failed(
		      @"The camera changed its focus during the run. The result "
		      @"would be wrong.");
		});
	}
	return held;
}

- (void)captureOutput:(AVCaptureOutput *)output
    didOutputSampleBuffer:(CMSampleBufferRef)sample
           fromConnection:(AVCaptureConnection *)connection
{
	(void)output;
	(void)connection;
	self.lastPicture = CACurrentMediaTime();
	if (@available(macOS 14.0, *)) {
		if (_device.reactionEffectsInProgress.count > 0) {
			return; // a hand gesture made macOS draw balloons or the like into the picture
		}
	}
	CVPixelBufferRef px = CMSampleBufferGetImageBuffer(sample);
	if (px == NULL || CVPixelBufferGetPlaneCount(px) < 1 ||
	    CVPixelBufferLockBaseAddress(px, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
		return;
	}
	const uint8_t *grey = CVPixelBufferGetBaseAddressOfPlane(px, 0);
	const int w = (int)CVPixelBufferGetWidthOfPlane(px, 0), h = (int)CVPixelBufferGetHeightOfPlane(px, 0);
	const int stride = (int)CVPixelBufferGetBytesPerRowOfPlane(px, 0);
	const int64_t ns = (int64_t)(CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)) * 1e9);
	if ([self focusHeld]) {
		run_picture(_run, grey, w, h, stride, ns);
	} else if (_run->phase == PHASE_WATCHING) {
		// Only look, to know when the screen is in view. No view is taken.
		struct m_mirror_marker_detector *d = m_mirror_marker_detector_create(w, h);
		m_mirror_marker_detect(d, grey, w, h, stride, &_run->markers);
		m_mirror_marker_detector_destroy(&d);
		run_note(_run, "Point the mirror so that the camera sees this screen");
	}
	CVPixelBufferUnlockBaseAddress(px, kCVPixelBufferLock_ReadOnly);
	self.afterPicture();
}

@end

/*
 *
 * The rendered stand-in for the camera.
 *
 */

static void
dry_scene(const struct run *r, struct mirror_render_scene *s)
{
	mirror_render_scene_init(s);
	s->screen_px[0] = r->screen_px[0];
	s->screen_px[1] = r->screen_px[1];
	s->screen_m[0] = r->screen_m[0];
	s->screen_m[1] = r->screen_m[1];
	s->layout = &r->layout;
	s->t_m[0] = 0.0015; // made up
	s->t_m[1] = r->screen_m[1] / 2 + 0.003;
	s->t_m[2] = -0.001;
	s->k[0] = 0.03;
	s->k[1] = -0.05;
	mirror_render_rotation(1.0, -0.4, 0.3, s->r);
	s->line_s = 20e-3 / s->height;
}

//! Rendered pictures into the run until it is over. @p stop may end it early.
static void
dry_run_feed(struct run *r, bool (^stop)(void), void (^after)(void))
{
	struct mirror_render_scene s;
	struct mirror_render_person p;
	dry_scene(r, &s);
	mirror_render_person_init(&p);
	uint8_t *px = malloc((size_t)s.width * s.height);
	const double dt = 1.0 / 8.0;
	snprintf(r->camera_key, sizeof(r->camera_key), "render:camera");
	r->focus = M_MIRROR_POSE_FOCUS_FIXED;
	r->framing = M_MIRROR_POSE_FRAMING_OFF;
	for (int i = 0; px != NULL && i < 1200 && r->phase == PHASE_WATCHING && !stop(); i++) {
		mirror_render_person_step(&p, i ? &r->st : NULL, dt, &s);
		s.seed = (uint32_t)i + 1;
		if (!mirror_render(&s, px)) {
			break;
		}
		run_picture(r, px, s.width, s.height, s.width, (int64_t)((1.0 + i * dt) * 1e9));
		after();
	}
	free(px);
	if (r->phase == PHASE_WATCHING && !stop()) {
		run_time_is_up(r);
		after();
	}
}

/*
 *
 * The window.
 *
 */

@interface PatternView : NSView
@property(nonatomic) const struct run *run;
@property(nonatomic) double level; // Of the markers, 0 .. 1
@end

@implementation PatternView
- (BOOL)isFlipped
{
	return YES;
}
- (BOOL)isOpaque
{
	return YES;
}
- (void)drawRect:(NSRect)dirty
{
	(void)dirty;
	CGContextRef c = NSGraphicsContext.currentContext.CGContext;
	CGContextSetShouldAntialias(c, false);
	[NSColor.blackColor setFill];
	NSRectFill(self.bounds);
	[[NSColor colorWithDeviceWhite:self.level alpha:1] setFill];
	const double pt = 1.0 / self.window.backingScaleFactor;
	const struct m_mirror_marker_layout *l = &self.run->layout;
	for (int id = 0; id < l->count; id++) {
		for (int row = 0; row < M_MIRROR_MARKER_CELLS; row++) {
			for (int col = 0; col < M_MIRROR_MARKER_CELLS; col++) {
				if (m_mirror_marker_cell(id, row, col)) {
					CGContextFillRect(c, CGRectMake((l->origin[id][0] + col * l->cell_px) * pt,
					                                (l->origin[id][1] + row * l->cell_px) * pt,
					                                l->cell_px * pt, l->cell_px * pt));
				}
			}
		}
	}
}
@end

//! The strip under the pattern: what to do, what the camera sees, camera on or
//! off.
@interface GuideView : NSView
@property(nonatomic) struct shown shown;
@property(nonatomic) double squareMm;
@property(nonatomic) int secondsLeft;
@property(nonatomic) BOOL cameraOn;
@property(nonatomic) BOOL dry;
@end

@implementation GuideView
- (BOOL)isFlipped
{
	return YES;
}

- (void)text:(NSString *)s at:(NSPoint)p size:(double)size color:(NSColor *)color width:(double)width bold:(BOOL)bold
{
	// Shrink rather than cut: every line is one line.
	NSFont *f = nil;
	NSDictionary *a = nil;
	for (double k = size; k > size * 0.4; k *= 0.94) {
		f = bold ? [NSFont boldSystemFontOfSize:k] : [NSFont systemFontOfSize:k];
		a = @{NSFontAttributeName : f, NSForegroundColorAttributeName : color};
		if ([s sizeWithAttributes:a].width <= width) {
			break;
		}
	}
	[s drawAtPoint:p withAttributes:a];
}

- (void)drawRect:(NSRect)dirty
{
	(void)dirty;
	[NSColor.blackColor setFill];
	NSRectFill(self.bounds);
	const double h = self.bounds.size.height, w = self.bounds.size.width;
	const double pad = h * 0.25; // clear of the rounded corners
	NSColor *white = [NSColor colorWithDeviceWhite:0.85 alpha:1];
	NSColor *soft = [NSColor colorWithDeviceWhite:0.6 alpha:1];
	NSColor *green = [NSColor colorWithDeviceRed:0.35 green:0.85 blue:0.45 alpha:1];
	NSColor *amber = [NSColor colorWithDeviceRed:0.95 green:0.7 blue:0.25 alpha:1];
	NSColor *red = [NSColor colorWithDeviceRed:1.0 green:0.35 blue:0.3 alpha:1];

	const struct shown *s = &_shown;
	const struct m_mirror_guide_status *st = &s->st;
	NSString *a = @"", *b = @"", *c = @"";
	NSColor *bc = amber;
	switch (s->phase) {
	case PHASE_READY:
		a = @"Hold a glass mirror 20 cm from the camera, facing this screen";
		b = @"Press Space to turn the camera on. Esc closes.";
		bc = green;
		c = [NSString stringWithFormat:
		                  @"Glass, not plastic, 15 cm or larger.  Ruler check: "
		                  @"each square should measure %.1f mm.",
		                  self.squareMm];
		break;
	case PHASE_WATCHING:
		a = [NSString stringWithFormat:@"%@%s", st->want_far ? @"Farther back. " : @"",
		                               st->target ? m_mirror_guide_want_text(st->want)
		                                          : "Hold the mirror facing the screen"];
		b = @(s->line[0][0] != '\0' ? s->line[0] : m_mirror_guide_state_text(st->state));
		bc = st->state == M_MIRROR_GUIDE_HOLD || st->state == M_MIRROR_GUIDE_ACCEPTED ? green : amber;
		c = [NSString stringWithFormat:@"%d of %d views", st->accepted, st->target ?: 12];
		if (st->measured) {
			c = [c stringByAppendingFormat:@"     mirror %.0f cm away (want %.0f), tilted %.0f\u00b0",
			                               st->distance_m * 100, st->want_distance_m * 100, st->tilt_deg];
			if (st->want != M_MIRROR_GUIDE_WANT_SQUARE) {
				c = [c stringByAppendingString:@" (want 12\u00b0)"];
			}
		}
		break;
	case PHASE_SOLVING:
		a = @"Working it out\u2026";
		c = [NSString stringWithFormat:@"%d views", st->accepted];
		break;
	case PHASE_OVER:
		a = @(s->line[0]);
		b = @(s->line[1]);
		bc = white;
		break;
	}
	const double map_h = h * 0.72, map_w = map_h * 16 / 9;
	const double text_w = w - 2 * pad - map_w - pad;
	[self text:a at:NSMakePoint(pad, h * 0.02) size:h * 0.27 color:white width:text_w bold:YES];
	[self text:b at:NSMakePoint(pad, h * 0.37) size:h * 0.20 color:bc width:text_w bold:YES];
	[self text:c at:NSMakePoint(pad, h * 0.68) size:h * 0.13 color:soft width:text_w bold:NO];

	// Outlines of the squares the camera found; no picture. Flipped like a
	// mirror.
	const NSRect map = NSMakeRect(w - pad - map_w, h * 0.02, map_w, map_h);
	[[NSColor colorWithDeviceWhite:0.35 alpha:1] setStroke];
	[NSBezierPath strokeRect:map];
	if (s->phase == PHASE_WATCHING && s->image_w > 0) {
		[bc setStroke];
		for (int i = 0; i < s->markers.count; i++) {
			NSBezierPath *q = [NSBezierPath bezierPath];
			for (int k = 0; k < 4; k++) {
				const double *u = s->markers.markers[i].corners_px[k];
				const NSPoint p = NSMakePoint(NSMaxX(map) - u[0] / s->image_w * map_w,
				                              NSMinY(map) + u[1] / s->image_h * map_h);
				k ? [q lineToPoint:p] : [q moveToPoint:p];
			}
			[q closePath];
			[q stroke];
		}
	}
	NSString *cam = self.dry        ? @"Dry run, no camera"
	                : self.cameraOn ? [NSString stringWithFormat:@"\u25cf CAMERA ON  %d:%02d  Esc stops",
	                                                             self.secondsLeft / 60, self.secondsLeft % 60]
	                                : @"Camera off";
	[self text:cam
	        at:NSMakePoint(NSMinX(map), h * 0.78)
	      size:h * 0.11
	     color:self.cameraOn ? red : soft
	     width:map_w
	      bold:YES];
}
@end

@interface PatternWindow : NSWindow
@end
@implementation PatternWindow
- (BOOL)canBecomeKeyWindow
{
	return YES;
}
- (BOOL)canBecomeMainWindow
{
	return YES;
}
@end

@interface MirrorApp : NSObject <NSApplicationDelegate>
@property(nonatomic) struct run *run;
@property(nonatomic) NSScreen *screen;
@property(nonatomic) int stripPx;
@property(nonatomic) int maxSeconds;
@property(nonatomic) BOOL dry;
@end

@implementation MirrorApp {
	PatternWindow *_window;
	PatternView *_pattern;
	GuideView *_guide;
	MirrorCamera *_camera;
	dispatch_queue_t _queue; // Feeds the run, one picture at a time
	NSTimer *_timer;
	id _keys, _awake;
	CFTimeInterval _started, _over, _bright;
	BOOL _asking;
	_Atomic(bool) _stopDry;
}

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
	(void)n;
	_queue = dispatch_queue_create("mirror-capture", DISPATCH_QUEUE_SERIAL);
	const NSRect f = self.screen.frame;
	_window = [[PatternWindow alloc] initWithContentRect:f
	                                           styleMask:NSWindowStyleMaskBorderless
	                                             backing:NSBackingStoreBuffered
	                                               defer:NO];
	_window.releasedWhenClosed = NO;
	_window.level = NSScreenSaverWindowLevel; // over the menu bar and the Dock
	_window.backgroundColor = NSColor.blackColor;
	_window.collectionBehavior =
	    NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;
	const double strip = self.stripPx / _window.backingScaleFactor;
	NSView *root = _window.contentView;
	_pattern = [[PatternView alloc] initWithFrame:root.bounds];
	_pattern.run = self.run;
	_pattern.level = 0.5;
	[root addSubview:_pattern];
	_guide = [[GuideView alloc] initWithFrame:NSMakeRect(0, 0, f.size.width, strip)];
	_guide.squareMm = self.run->square_mm;
	_guide.dry = self.dry;
	[root addSubview:_guide positioned:NSWindowAbove relativeTo:_pattern];
	[_window setFrame:f display:YES];
	[NSApp activateIgnoringOtherApps:YES];
	[_window makeKeyAndOrderFront:nil];
	_awake = [NSProcessInfo.processInfo
	    beginActivityWithOptions:NSActivityIdleDisplaySleepDisabled | NSActivityUserInitiated
	                      reason:@"calibration pattern on screen"];
	__weak MirrorApp *me = self;
	_keys = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown
	                                              handler:^NSEvent *(NSEvent *e) {
		                                        [me key:e.keyCode];
		                                        return nil;
	                                              }];
	_timer = [NSTimer scheduledTimerWithTimeInterval:0.25
	                                          target:self
	                                        selector:@selector(tick)
	                                        userInfo:nil
	                                         repeats:YES];
	if (self.dry) {
		[self performSelector:@selector(begin) withObject:nil afterDelay:0.5];
	}
}

- (void)key:(unsigned short)code
{
	if (code == 53) { // Esc, at any time
		if (_guide.shown.phase != PHASE_OVER) {
			printf("Stopped. Nothing more is written.\n");
			self.run->exit_code = 1;
		}
		[self quit];
	} else if (_guide.shown.phase == PHASE_OVER) {
		[self quit];
	} else if (code == 49 && !_asking && _guide.shown.phase == PHASE_READY) { // Space
		[self begin];
	}
}

- (void)begin
{
	_asking = YES;
	if (self.dry) {
		[self startWatching];
		return;
	}
	// The one place that leads to a camera, reached by the Space key only.
	switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]) {
	case AVAuthorizationStatusAuthorized: [self startWatching]; break;
	case AVAuthorizationStatusNotDetermined: {
		_window.level = NSNormalWindowLevel; // let the system's question through
		[AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
		                         completionHandler:^(BOOL ok) {
			                   dispatch_async(dispatch_get_main_queue(), ^{
				             self->_window.level = NSScreenSaverWindowLevel;
				             [NSApp activateIgnoringOtherApps:YES];
				             [self->_window makeKeyAndOrderFront:nil];
				             if (ok) {
					             [self startWatching];
				             } else {
					             [self fail:@"The camera is not allowed."];
				             }
			                   });
		                         }];
		break;
	}
	default:
		[self fail:
		          @"The camera is not allowed. Allow it for this terminal in "
		          @"System Settings, Privacy, Camera."];
		break;
	}
}

- (void)startWatching
{
	struct run *r = self.run;
	r->phase = PHASE_WATCHING;
	_started = CACurrentMediaTime();
	__weak MirrorApp *me = self;
	void (^after)(void) = ^{
	  __block struct shown s;
	  run_snapshot(r, &s);
	  dispatch_async(dispatch_get_main_queue(), ^{
	    [me show:s];
	  });
	};
	if (self.dry) {
		dispatch_async(_queue, ^{
		  dry_run_feed(
		      r,
		      ^bool {
			MirrorApp *a = me;
			return a == nil || a->_stopDry;
		      },
		      after);
		});
	} else {
		_camera = [[MirrorCamera alloc] init];
		_camera.run = r;
		_camera.afterPicture = after;
		_camera.failed = ^(NSString *why) {
		  [me fail:why];
		};
		NSString *why = [_camera startOnQueue:_queue];
		if (why != nil) {
			[self fail:why];
			return;
		}
		_guide.cameraOn = YES;
	}
	after();
}

- (void)show:(struct shown)s
{
	if (_guide.shown.phase == PHASE_OVER) {
		return; // an error is on the screen: a late picture does not take it away
	}
	_guide.shown = s;
	if (s.phase == PHASE_OVER) {
		[self cameraOff];
		_over = CACurrentMediaTime();
	}
	// Washed out markers: draw them darker.
	const CFTimeInterval now = CACurrentMediaTime();
	if (s.st.state != M_MIRROR_GUIDE_TOO_BRIGHT) {
		_bright = 0;
	} else if (_bright == 0) {
		_bright = now;
	} else if (now - _bright > 1.0 && _pattern.level > 0.12) {
		_pattern.level *= 0.75;
		_pattern.needsDisplay = YES;
		_bright = 0;
	}
	_guide.needsDisplay = YES;
}

- (void)cameraOff
{
	[_camera stop];
	_camera = nil;
	_guide.cameraOn = NO;
	_guide.needsDisplay = YES;
}

- (void)fail:(NSString *)why
{
	if (_guide.shown.phase == PHASE_OVER) {
		return;
	}
	[self cameraOff];
	printf("Stopped: %s\n", why.UTF8String);
	fflush(stdout);
	struct shown s = {.phase = PHASE_OVER};
	snprintf(s.line[0], sizeof(s.line[0]), "%s", why.UTF8String);
	snprintf(s.line[1], sizeof(s.line[1]), "The camera is off. Press any key to close.");
	_guide.shown = s;
	_guide.needsDisplay = YES;
	_over = CACurrentMediaTime();
	self.run->exit_code = 1;
}

- (void)tick
{
	const CFTimeInterval now = CACurrentMediaTime();
	if (_guide.shown.phase == PHASE_OVER) {
		// Do not leave a full-screen window behind.
		if (now - _over > (self.dry ? 3 : 120)) {
			[self quit];
		}
		return;
	}
	if (_camera != nil) {
		const int left = self.maxSeconds - (int)(now - _started);
		_guide.secondsLeft = MAX(left, 0);
		_guide.needsDisplay = YES;
		NSString *effect = [_camera effectInTheWay];
		if (effect != nil) {
			[self fail:effect];
		} else if (_guide.shown.phase == PHASE_WATCHING && now - _camera.lastPicture > 4) {
			[self fail:@"The camera gives no pictures. Is another program using it?"];
		} else if (left <= 0) {
			// Off first, then work with what there is.
			[self cameraOff];
			struct run *r = self.run;
			dispatch_async(_queue, ^{
			  run_time_is_up(r);
			  __block struct shown s;
			  run_snapshot(r, &s);
			  dispatch_async(dispatch_get_main_queue(), ^{
			    [self show:s];
			  });
			});
		}
	} else if (self.dry && now - _started > self.maxSeconds && _started > 0) {
		[self quit];
	}
}

- (void)applicationDidResignActive:(NSNotification *)n
{
	(void)n;
	// Without the keyboard Esc does not work, so the camera must not stay on.
	if (_camera != nil) {
		[self fail:@"Another program came to the front."];
	}
}

- (void)quit
{
	[_timer invalidate];
	[NSEvent removeMonitor:_keys];
	_stopDry = true;
	[self cameraOff];
	[_window orderOut:nil];
	[NSProcessInfo.processInfo endActivity:_awake];
	fflush(stdout);
	exit(self.run->exit_code);
}

@end

/*
 *
 * Start.
 *
 */

static int
self_test(void)
{
	int failed = 0;
#define CHECK(c)                                                                                                       \
	do {                                                                                                           \
		if (!(c)) {                                                                                            \
			printf("FAILED: %s (line %d)\n", #c, __LINE__);                                                \
			failed++;                                                                                      \
		}                                                                                                      \
	} while (0)
	const struct camera_facts good = {true, false, 'bltn', false, true, "Built-in Camera"};
	CHECK(camera_refusal(&good) == NULL);
	struct camera_facts c = good;
	c.continuity = true;
	CHECK(camera_refusal(&c) != NULL);
	c = good;
	c.model = "iPhone0,0"; // reported as built-in when the program does not ask
	                       // for the real type
	CHECK(camera_refusal(&c) != NULL);
	c = good;
	c.type_built_in = false;
	CHECK(camera_refusal(&c) != NULL);
	c = good;
	c.transport = 'usb ';
	CHECK(camera_refusal(&c) != NULL);
	c.transport = 'virt';
	CHECK(camera_refusal(&c) != NULL);
	c.transport = 0;
	CHECK(camera_refusal(&c) != NULL);
	c = good;
	c.suspended = true;
	CHECK(camera_refusal(&c) != NULL);
	c = good;
	c.has_video = false;
	CHECK(camera_refusal(&c) != NULL);

	CHECK(display_refusal("provider:sim-tracking", "EXTERNAL_OK") == NULL);
	CHECK(display_refusal("nominal", "EXTERNAL_OK") == NULL);
	CHECK(display_refusal("dp", "EXTERNAL_OK") != NULL);
	CHECK(display_refusal("dp", "OWN") != NULL);
	CHECK(display_refusal("provider:sim-tracking", "OWN") != NULL);
	CHECK(display_refusal("nominal", "FIXED") != NULL);
	CHECK(display_refusal("nominal", NULL) != NULL);
	CHECK(display_refusal(NULL, "EXTERNAL_OK") != NULL);
	CHECK(display_refusal("", "EXTERNAL_OK") != NULL);
	CHECK(display_refusal("something new", "EXTERNAL_OK") != NULL);

	CHECK(shape_fits(2560, 1600, 286, 179));
	CHECK(!shape_fits(2560, 1520, 286, 179)); // the notch strip hidden
	CHECK(!shape_fits(2560, 1600, 0, 0));
#undef CHECK
	printf("self-test: %s\n", failed ? "FAILED" : "passed");
	return failed ? 1 : 0;
}

static int
usage(void)
{
	printf(
	    "Usage: mirror_capture [--out <dir>] [--square-mm <mm>] "
	    "[--max-seconds <s>] [--cli <displayxr-cli>]\n"
	    "       mirror_capture --dry-run [--no-window] [--out <dir>]\n"
	    "       mirror_capture --self-test\n\n"
	    "One guided mirror calibration run with this computer's screen and "
	    "built-in camera.\n"
	    "The camera goes on when you press Space, and off on Esc, at the end, "
	    "or when time is up.\n"
	    "  --out          where the result file goes (default ./mirror-runs)\n"
	    "  --square-mm    the outer edge of one square as measured with a "
	    "ruler, when it is not\n"
	    "                 what the screen says it should be\n"
	    "  --max-seconds  longest time the camera is on (default 300, at most "
	    "%d)\n"
	    "  --cli          the displayxr-cli to ask about this display\n"
	    "  --dry-run      rendered pictures instead of the camera\n",
	    MAX_SECONDS);
	return 1;
}

int
main(int argc, const char **argv)
{
	@autoreleasepool {
		const char *out = "mirror-runs", *cli = NULL;
		bool dry = false, window = true;
		double square_mm = 0, seconds = 300;
		for (int i = 1; i < argc; i++) {
			const char *next = i + 1 < argc ? argv[i + 1] : NULL;
			if (strcmp(argv[i], "--self-test") == 0) {
				return self_test();
			} else if (strcmp(argv[i], "--dry-run") == 0) {
				dry = true;
			} else if (strcmp(argv[i], "--no-window") == 0) {
				window = false;
			} else if (strcmp(argv[i], "--out") == 0 && next != NULL) {
				out = argv[++i];
			} else if (strcmp(argv[i], "--cli") == 0 && next != NULL) {
				cli = argv[++i];
			} else if (strcmp(argv[i], "--square-mm") == 0 && next != NULL) {
				square_mm = atof(argv[++i]);
				if (!(square_mm > 5 && square_mm < 500)) {
					return usage();
				}
			} else if (strcmp(argv[i], "--max-seconds") == 0 && next != NULL) {
				seconds = atof(argv[++i]);
				if (!(seconds >= 1 && seconds <= MAX_SECONDS)) {
					return usage();
				}
			} else {
				return usage();
			}
		}
		if (!window && !dry) {
			printf(
			    "--no-window goes with --dry-run only: the camera needs the "
			    "window that says it is on.\n");
			return 1;
		}

		static struct run run;
		run.out_dir = out;
		run.synthetic = dry;
		snprintf(run.screen_key, sizeof(run.screen_key), "built-in");
		NSError *e = nil;
		NSString *dir = [NSFileManager.defaultManager stringWithFileSystemRepresentation:out
		                                                                          length:strlen(out)];
		if (![NSFileManager.defaultManager createDirectoryAtPath:dir
		                             withIntermediateDirectories:YES
		                                              attributes:nil
		                                                   error:&e] ||
		    ![NSFileManager.defaultManager isWritableFileAtPath:dir]) {
			printf("Cannot write to '%s'.\n", out);
			return 1;
		}

		// The screen: the real one, or a made-up one without a window.
		NSScreen *screen = nil;
		int top_px = 0;
		run.screen_px[0] = 2560;
		run.screen_px[1] = 1600;
		run.screen_m[0] = 0.2912;
		run.screen_m[1] = 0.1820;
		if (window) {
			[NSApplication sharedApplication];
			[NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
			screen = built_in_screen();
			if (screen == nil) {
				printf(
				    "This needs the computer's own screen: open the lid, and do not "
				    "mirror it to another.\n");
				return 1;
			}
			const CGDirectDisplayID id = [screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
			const CGSize mm = CGDisplayScreenSize(id);
			run.screen_px[0] = (int)lround(screen.frame.size.width * screen.backingScaleFactor);
			run.screen_px[1] = (int)lround(screen.frame.size.height * screen.backingScaleFactor);
			run.screen_m[0] = mm.width * 1e-3;
			run.screen_m[1] = mm.height * 1e-3;
			if (@available(macOS 12.0, *)) {
				top_px = (int)ceil(screen.safeAreaInsets.top * screen.backingScaleFactor);
			}
			if (!shape_fits(run.screen_px[0], run.screen_px[1], mm.width, mm.height)) {
				printf(
				    "The screen says it is %.0f x %.0f mm with %d x %d pixels, "
				    "which does not fit together.\n"
				    "Choose the default resolution in System Settings, Displays.\n",
				    mm.width, mm.height, run.screen_px[0], run.screen_px[1]);
				return 1;
			}
			const char *no = ask_about_display(cli ? @(cli) : nil, id, &run);
			if (no != NULL && !dry) {
				printf("Not on this display: %s.\n", no);
				return 1;
			}
			printf("Display %s: %s.\n", run.screen_key, no ? no : "it does not track its viewer, fine");
		}
		const int strip_px = (int)(run.screen_px[1] * 0.15);
		if (!m_mirror_marker_layout_make(0, top_px, run.screen_px[0], run.screen_px[1] - top_px - strip_px,
		                                 MIN_MARKERS_ON_SCREEN, &run.layout)) {
			printf("The pattern does not fit on this screen.\n");
			return 1;
		}
		const double side_px = M_MIRROR_MARKER_CELLS * run.layout.cell_px;
		run.square_mm = side_px * run.screen_m[0] * 1e3 / run.screen_px[0];
		if (square_mm > 0) {
			const double k = square_mm / run.square_mm;
			if (fabs(k - 1) > 0.1) {
				printf(
				    "A square should measure about %.1f mm. %.1f mm is too far off "
				    "to be right.\n",
				    run.square_mm, square_mm);
				return 1;
			}
			run.screen_m[0] *= k;
			run.screen_m[1] *= k;
			run.square_mm = square_mm;
			run.square_measured_mm = square_mm;
			run.ruler = true;
		}
		printf("Pattern: %d squares of %.1f mm.\n", run.layout.count, run.square_mm);
		fflush(stdout);

		if (!window) {
			run.phase = PHASE_WATCHING;
			dry_run_feed(&run,
			             ^bool {
				       return false;
			             },
			             ^{
			             });
			printf("%s %s\n", run.over[0], run.over[1]);
			return run.exit_code;
		}
		static MirrorApp *app; // the application does not keep its delegate
		app = [[MirrorApp alloc] init];
		app.run = &run;
		app.screen = screen;
		app.stripPx = strip_px;
		app.maxSeconds = (int)seconds;
		app.dry = dry;
		NSApp.delegate = app;
		[NSApp run];
	}
	return 0;
}
