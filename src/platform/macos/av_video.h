/**
 * @file src/platform/macos/av_video.h
 * @brief Declarations for video capture on macOS.
 */
#pragma once

// platform includes
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>

/**
 * @brief macOS capture session and video output handles.
 */
struct CaptureSession {
  AVCaptureVideoDataOutput *output;  ///< Output.
  NSCondition *captureStopped;  ///< Capture stopped.
};

/**
 * @brief AVFoundation video capture controller used by the macOS backend.
 */
@interface AVVideo: NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>

/**
 * @brief Display ID property.
 */
@property (nonatomic, assign) CGDirectDisplayID displayID;
/**
 * @brief Min frame duration property.
 */
@property (nonatomic, assign) CMTime minFrameDuration;
/**
 * @brief Pixel format property.
 */
@property (nonatomic, assign) OSType pixelFormat;
/**
 * @brief Frame width property.
 */
@property (nonatomic, assign) int frameWidth;
/**
 * @brief Frame height property.
 */
@property (nonatomic, assign) int frameHeight;

/**
 * @brief Objective-C block invoked for each captured sample buffer.
 */
typedef bool (^FrameCallbackBlock)(CMSampleBufferRef);

/**
 * @brief Capture session that owns the active AVFoundation inputs and outputs.
 */
@property (nonatomic, assign) AVCaptureSession *session;
/**
 * @brief Video outputs property.
 */
@property (nonatomic, assign) NSMapTable<AVCaptureConnection *, AVCaptureVideoDataOutput *> *videoOutputs;
/**
 * @brief Capture callbacks property.
 */
@property (nonatomic, assign) NSMapTable<AVCaptureConnection *, FrameCallbackBlock> *captureCallbacks;
/**
 * @brief Capture signals property.
 */
@property (nonatomic, assign) NSMapTable<AVCaptureConnection *, dispatch_semaphore_t> *captureSignals;

/**
 * @brief Initialize AVFoundation capture for a display and frame rate.
 *
 * @param displayID Display ID.
 * @param frameRate Frame rate.
 * @return Initialized AVVideo instance, or nil on failure.
 */
- (id)initWithDisplay:(CGDirectDisplayID)displayID frameRate:(int)frameRate;

/**
 * @brief Initialize AVFoundation capture for a display, optionally deferring session start.
 *
 * @param displayID Display ID.
 * @param frameRate Frame rate.
 * @param startImmediately YES to start the capture session now, NO to let capture:() start it later.
 * @return Initialized AVVideo instance, or nil on failure.
 */
- (id)initWithDisplay:(CGDirectDisplayID)displayID frameRate:(int)frameRate startImmediately:(BOOL)startImmediately;

/**
 * @brief Set frame width frame height.
 *
 * @param frameWidth Frame width.
 * @param frameHeight Frame height.
 */
- (void)setFrameWidth:(int)frameWidth frameHeight:(int)frameHeight;
/**
 * @brief Set whether the display input includes the cursor in captured frames.
 *
 * @param visible Whether to capture the cursor.
 */
- (void)setCapturesCursor:(BOOL)visible;
/**
 * @brief Start frame delivery.
 *
 * @param frameCallback Frame callback.
 * @return Semaphore signaled when capture stops, or nil if capture could not start.
 */
- (dispatch_semaphore_t)capture:(FrameCallbackBlock)frameCallback;

/**
 * @brief Apply cursor visibility before starting capture and poll it until capture stops.
 *
 * @param frameCallback Frame callback.
 * @param cursorVisibility Returns whether captured frames should include the cursor.
 * @return YES when capture stops normally, or NO if capture could not start.
 */
- (BOOL)capture:(FrameCallbackBlock)frameCallback cursorVisibility:(BOOL (^)(void))cursorVisibility;

@end
