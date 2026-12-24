/*
 * Copies what clients draw in shared memory to the GPU a little at a time between frames,
 * so that no frame waits for a window's worth of pixels, which takes longer than a frame
 * has. A commit that would copy a lot is held back, as one is until its explicit sync point,
 * and applied once its texture is ready.
 */
#include <GLES3/gl3.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/util/log.h>

#include "render/egl.h"
#include "render/fx_renderer/fx_renderer.h"
#include "render/pixel_format.h"
#include "scenefx/render/fx_renderer/fx_renderer.h"

// Fewer pixels than this are copied as they're committed.
#define FEW_PIXELS (512 * 512)
// How long copying goes on before anything else has its turn, and how much is copied before
// looking at the time again.
#define TURN_NSEC 500000
#define COPY_SIZE (256 * 1024)
// Pixels go through pieces of memory kept for it, as a driver's own would be made for each
// copy, and freed many at once in the middle of a later frame.
#define PIECE_SIZE (4 * 1024 * 1024)
#define PIECES 8

struct fx_upload_piece {
	GLuint buffer;
	GLsync sent; // until the GPU has read it
};

struct fx_uploads {
	struct fx_renderer *renderer;
	struct wl_event_source *turn; // ready while there's something to copy
	int turn_fd;
	struct wl_event_source *wait; // until the GPU may have read a piece

	struct fx_upload_piece pieces[PIECES];
	int piece; // being filled, with rows of the first upload that isn't done

	struct wl_listener new_surface;
	struct wl_listener compositor_destroy;
};

struct fx_upload_surface {
	struct fx_uploads *uploads;
	struct wlr_surface *surface;

	struct wl_listener client_commit;
	struct wl_listener commit;
	struct wl_listener destroy;
};

struct fx_upload {
	struct wl_list link; // fx_renderer.uploads
	struct wlr_surface *surface;
	uint32_t seq; // of the commit held back
	struct wlr_buffer *buffer;
	struct wlr_texture *texture; // NULL once taken
	int rows; // copied so far
	int sent; // of those, how many the GPU has been told to read
};

static bool upload_is_done(const struct fx_upload *upload) {
	return upload->rows >= upload->buffer->height;
}

static void upload_destroy(struct fx_upload *upload) {
	wl_list_remove(&upload->link);
	wlr_texture_destroy(upload->texture);
	wlr_buffer_unlock(upload->buffer);
	free(upload);
}

static struct fx_upload *find_done(struct fx_renderer *renderer, struct wlr_buffer *buffer) {
	struct fx_upload *upload;
	wl_list_for_each(upload, &renderer->uploads, link) {
		if (upload->buffer == buffer && upload->texture != NULL && upload_is_done(upload)) {
			return upload;
		}
	}
	return NULL;
}

bool fx_upload_is_ready(struct fx_renderer *renderer, struct wlr_buffer *buffer) {
	return find_done(renderer, buffer) != NULL;
}

struct wlr_texture *fx_upload_take(struct fx_renderer *renderer, struct wlr_buffer *buffer) {
	struct fx_upload *upload = find_done(renderer, buffer);
	if (upload == NULL) {
		return NULL;
	}
	struct wlr_texture *texture = upload->texture;
	upload->texture = NULL;
	return texture;
}

static struct fx_upload *next_upload(struct fx_uploads *uploads) {
	struct fx_upload *upload;
	wl_list_for_each(upload, &uploads->renderer->uploads, link) {
		if (!upload_is_done(upload)) {
			return upload;
		}
	}
	return NULL;
}

// Has the GPU read the rows in the current piece into their texture.
static void send_piece(struct fx_uploads *uploads, struct fx_upload *upload, size_t stride) {
	struct fx_upload_piece *piece = &uploads->pieces[uploads->piece];
	struct fx_texture *texture = fx_get_texture(upload->texture);
	const struct fx_pixel_format *format = get_fx_format_from_drm(texture->drm_format);
	const struct wlr_pixel_format_info *info = drm_get_pixel_format_info(texture->drm_format);

	glBindTexture(GL_TEXTURE_2D, texture->tex);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, stride / info->bytes_per_block);
	glTexSubImage2D(GL_TEXTURE_2D, 0, 0, upload->sent, upload->buffer->width,
		upload->rows - upload->sent, format->gl_format, format->gl_type, NULL);
	glPixelStorei(GL_UNPACK_ROW_LENGTH_EXT, 0);
	glBindTexture(GL_TEXTURE_2D, 0);

	piece->sent = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();
	upload->sent = upload->rows;
	uploads->piece = (uploads->piece + 1) % PIECES;
}

// Copies some rows, and returns false if the GPU has yet to read what the piece last held.
static bool copy_rows(struct fx_uploads *uploads, struct fx_upload *upload) {
	struct fx_upload_piece *piece = &uploads->pieces[uploads->piece];
	if (piece->sent != NULL) {
		if (glClientWaitSync(piece->sent, 0, 0) == GL_TIMEOUT_EXPIRED) {
			return false;
		}
		glDeleteSync(piece->sent);
		piece->sent = NULL;
	}

	void *data, *into = NULL;
	uint32_t format;
	size_t stride;
	if (wlr_buffer_begin_data_ptr_access(upload->buffer, WLR_BUFFER_DATA_PTR_ACCESS_READ,
			&data, &format, &stride)) {
		int height = upload->buffer->height;
		int end = upload->sent + (int)(PIECE_SIZE / stride);
		end = end < height ? end : height;
		int rows = COPY_SIZE / stride > 0 ? COPY_SIZE / stride : 1;
		rows = rows < end - upload->rows ? rows : end - upload->rows;

		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, piece->buffer);
		into = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, (upload->rows - upload->sent) * stride,
			rows * stride, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
		if (into != NULL) {
			memcpy(into, (char *)data + upload->rows * stride, rows * stride);
			glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
			upload->rows += rows;
			if (upload->rows == end) {
				send_piece(uploads, upload, stride);
			}
		}
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		wlr_buffer_end_data_ptr_access(upload->buffer);
	}

	if (into == NULL) {
		// It's copied whole as it's applied instead.
		wlr_texture_destroy(upload->texture);
		upload->texture = NULL;
		upload->rows = upload->buffer->height;
	}
	if (upload_is_done(upload)) {
		// This may apply the commit, which destroys the upload.
		wlr_surface_unlock_cached(upload->surface, upload->seq);
	}
	return true;
}

static int64_t now_nsec(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int handle_turn(int fd, uint32_t mask, void *data) {
	struct fx_uploads *uploads = data;
	struct wlr_egl_context prev_ctx;
	wlr_egl_make_current(uploads->renderer->egl, &prev_ctx);

	int64_t end = now_nsec() + TURN_NSEC;
	struct fx_upload *upload;
	bool waits = false;
	while (!waits && (upload = next_upload(uploads)) != NULL && now_nsec() < end) {
		waits = !copy_rows(uploads, upload);
	}

	if (waits || upload == NULL) {
		wl_event_source_fd_update(uploads->turn, 0);
	}
	if (waits) {
		wl_event_source_timer_update(uploads->wait, 1);
	}
	wlr_egl_restore_context(&prev_ctx);
	return 0;
}

static int handle_wait(void *data) {
	struct fx_uploads *uploads = data;
	wl_event_source_fd_update(uploads->turn, WL_EVENT_READABLE);
	return 0;
}

static int64_t region_pixels(const pixman_region32_t *region, int width, int height) {
	pixman_region32_t within;
	pixman_region32_init(&within);
	pixman_region32_intersect_rect(&within, region, 0, 0, width, height);
	int64_t pixels = 0;
	int len = 0;
	const pixman_box32_t *rects = pixman_region32_rectangles(&within, &len);
	for (int i = 0; i < len; i++) {
		pixels += (int64_t)(rects[i].x2 - rects[i].x1) * (rects[i].y2 - rects[i].y1);
	}
	pixman_region32_fini(&within);
	return pixels;
}

// About how many pixels applying the surface's pending commit copies.
static int64_t pixels_to_copy(const struct wlr_surface *surface) {
	const struct wlr_surface_state *pending = &surface->pending;
	int width = pending->buffer->width, height = pending->buffer->height;
	int64_t whole = (int64_t)width * height;
	const struct wlr_client_buffer *drawn = surface->buffer;

	// Only a texture of the same size that nothing else shows is updated in place.
	if (drawn == NULL || drawn->base.width != width || drawn->base.height != height ||
			drawn->base.n_locks - drawn->n_ignore_locks > 1) {
		return whole;
	}

	int64_t pixels = region_pixels(&pending->buffer_damage, width, height);
	int64_t area = (int64_t)pending->width * pending->height;
	if (area > 0) {
		pixels += region_pixels(&pending->surface_damage, pending->width, pending->height) * whole / area;
	}
	return pixels;
}

static void surface_handle_client_commit(struct wl_listener *listener, void *data) {
	struct fx_upload_surface *follower = wl_container_of(listener, follower, client_commit);
	struct fx_uploads *uploads = follower->uploads;
	struct wlr_surface *surface = follower->surface;
	struct wlr_buffer *buffer = surface->pending.buffer;
	struct wlr_shm_attributes shm;

	if (!(surface->pending.committed & WLR_SURFACE_STATE_BUFFER) || buffer == NULL ||
			!wlr_buffer_get_shm(buffer, &shm) || shm.stride > PIECE_SIZE ||
			pixels_to_copy(surface) < FEW_PIXELS) {
		return;
	}

	struct wlr_texture *texture = fx_texture_from_pixels(&uploads->renderer->wlr_renderer,
		shm.format, shm.stride, buffer->width, buffer->height, NULL);
	struct fx_upload *upload = texture ? calloc(1, sizeof(*upload)) : NULL;
	if (upload == NULL) {
		wlr_texture_destroy(texture);
		return;
	}

	upload->surface = surface;
	upload->seq = wlr_surface_lock_pending(surface);
	upload->buffer = wlr_buffer_lock(buffer);
	upload->texture = texture;
	wl_list_insert(uploads->renderer->uploads.prev, &upload->link);
	wl_event_source_fd_update(uploads->turn, WL_EVENT_READABLE);
}

// Lets go of what was copied for commits applied by now. One may have been merged into a
// later one, and its texture never taken.
static void surface_handle_commit(struct wl_listener *listener, void *data) {
	struct fx_upload_surface *follower = wl_container_of(listener, follower, commit);
	struct fx_upload *upload, *tmp;
	wl_list_for_each_safe(upload, tmp, &follower->uploads->renderer->uploads, link) {
		if (upload->surface == follower->surface &&
				(int32_t)(follower->surface->current.seq - upload->seq) >= 0) {
			upload_destroy(upload);
		}
	}
}

static void surface_handle_destroy(struct wl_listener *listener, void *data) {
	struct fx_upload_surface *follower = wl_container_of(listener, follower, destroy);
	struct fx_upload *upload, *tmp;
	// Commits held back go with the surface, so there's nothing to unlock.
	wl_list_for_each_safe(upload, tmp, &follower->uploads->renderer->uploads, link) {
		if (upload->surface == follower->surface) {
			upload_destroy(upload);
		}
	}
	wl_list_remove(&follower->client_commit.link);
	wl_list_remove(&follower->commit.link);
	wl_list_remove(&follower->destroy.link);
	free(follower);
}

static void handle_new_surface(struct wl_listener *listener, void *data) {
	struct fx_uploads *uploads = wl_container_of(listener, uploads, new_surface);
	struct fx_upload_surface *follower = calloc(1, sizeof(*follower));
	if (follower == NULL) {
		return;
	}
	follower->uploads = uploads;
	follower->surface = data;
	follower->client_commit.notify = surface_handle_client_commit;
	wl_signal_add(&follower->surface->events.client_commit, &follower->client_commit);
	follower->commit.notify = surface_handle_commit;
	wl_signal_add(&follower->surface->events.commit, &follower->commit);
	follower->destroy.notify = surface_handle_destroy;
	wl_signal_add(&follower->surface->events.destroy, &follower->destroy);
}

static void uploads_destroy(struct fx_uploads *uploads) {
	struct wlr_egl_context prev_ctx;
	wlr_egl_make_current(uploads->renderer->egl, &prev_ctx);
	for (int i = 0; i < PIECES; i++) {
		glDeleteSync(uploads->pieces[i].sent);
		glDeleteBuffers(1, &uploads->pieces[i].buffer);
	}
	wlr_egl_restore_context(&prev_ctx);

	if (uploads->turn != NULL) {
		wl_event_source_remove(uploads->turn);
	}
	if (uploads->wait != NULL) {
		wl_event_source_remove(uploads->wait);
	}
	if (uploads->turn_fd >= 0) {
		close(uploads->turn_fd);
	}
	free(uploads);
}

static void handle_compositor_destroy(struct wl_listener *listener, void *data) {
	struct fx_uploads *uploads = wl_container_of(listener, uploads, compositor_destroy);
	wl_list_remove(&uploads->new_surface.link);
	wl_list_remove(&uploads->compositor_destroy.link);
	uploads_destroy(uploads);
}

bool fx_uploads_create(struct wlr_compositor *compositor, struct wl_event_loop *loop) {
	struct fx_uploads *uploads = calloc(1, sizeof(*uploads));
	if (uploads == NULL) {
		return false;
	}
	uploads->renderer = fx_get_renderer(compositor->renderer);

	struct wlr_egl_context prev_ctx;
	wlr_egl_make_current(uploads->renderer->egl, &prev_ctx);
	const char *version = (const char *)glGetString(GL_VERSION);
	bool gles3 = version != NULL && strncmp(version, "OpenGL ES 3", 11) == 0;
	for (int i = 0; gles3 && i < PIECES; i++) {
		glGenBuffers(1, &uploads->pieces[i].buffer);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, uploads->pieces[i].buffer);
		glBufferData(GL_PIXEL_UNPACK_BUFFER, PIECE_SIZE, NULL, GL_STREAM_DRAW);
		glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	}
	wlr_egl_restore_context(&prev_ctx);

	// Always readable, and listened to only while there's something to copy.
	uploads->turn_fd = eventfd(1, EFD_CLOEXEC);
	if (uploads->turn_fd >= 0) {
		uploads->turn = wl_event_loop_add_fd(loop, uploads->turn_fd, 0, handle_turn, uploads);
	}
	uploads->wait = wl_event_loop_add_timer(loop, handle_wait, uploads);
	if (!gles3 || uploads->turn == NULL || uploads->wait == NULL) {
		wlr_log(WLR_ERROR, "Buffers are copied whole as they're committed, not between frames");
		uploads_destroy(uploads);
		return false;
	}

	uploads->new_surface.notify = handle_new_surface;
	wl_signal_add(&compositor->events.new_surface, &uploads->new_surface);
	uploads->compositor_destroy.notify = handle_compositor_destroy;
	wl_signal_add(&compositor->events.destroy, &uploads->compositor_destroy);
	return true;
}
