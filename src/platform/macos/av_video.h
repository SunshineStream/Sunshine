/**
 * @file src/platform/macos/av_video.h
 * @brief Declarations for video capture on macOS.
 */
#pragma once

// platform includes
#import <AVFoundation/AVFoundation.h>
#import <CoreGraphics/CoreGraphics.h>

/**
 * @brief Reason the AVFoundation capture loop returned.
 */
typedef enum AVVideoCaptureResult {
  AVVideoCaptureFailed,  ///< The session could not start delivering video.
  AVVideoCaptureStopped,  ///< The caller requested shutdown.
  AVVideoCaptureWoke,  ///< Rebuild the stream after display sleep.
} AVVideoCaptureResult;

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
 * @brief Process a frame or a timeout on the capture thread.
 * A null sample lets the caller check for interruption even while the display sleeps.
 * @return False to stop capture.
 */
typedef bool (^FrameCallbackBlock)(CMSampleBufferRef);

/**
 * @brief Capture session that owns the active AVFoundation inputs and outputs.
 */
@property (nonatomic, assign) AVCaptureSession *session;

/**
 * @brief Initialize AVFoundation capture for a display and frame rate.
 *
 * @param displayID Display ID.
 * @param frameRate Frame rate.
 * @return Initialized AVVideo instance, or nil on failure.
 */
- (id)initWithDisplay:(CGDirectDisplayID)displayID frameRate:(int)frameRate;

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
 * @brief Run a single capture loop until interrupted or the display wakes.
 *
 * @param frameCallback Receives a borrowed sample or NULL on a poll timeout.
 * @param cursorVisibility Returns whether captured frames should include the cursor.
 * @return Why capture ended, after detaching and draining the output.
 */
- (AVVideoCaptureResult)capture:(FrameCallbackBlock)frameCallback cursorVisibility:(BOOL (^)(void))cursorVisibility;

@end
