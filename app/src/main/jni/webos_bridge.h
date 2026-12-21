#ifndef WEBOS_BRIDGE_H
#define WEBOS_BRIDGE_H

#include <stddef.h>

#include <stddef.h>
#include <stdint.h>
#include <sys/time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Time */
struct timeb {
    time_t time;
    unsigned short millitm;
    short timezone;
    short dstflag;
};
int ftime(struct timeb *tp);

/* Glib Base64 */
char *g_base64_encode(const unsigned char *data, size_t len);
unsigned char *g_base64_decode(const char *text, size_t *out_len);
void g_free(void *ptr);

/* NDL (Native Development Layer) webOS */
typedef int (*NDL_Callback)(void *params, void *user_data);
int NDL_ServiceInit(int timeout);
int NDL_ServiceQuit(int reason);
int NDL_ServiceCall(const char *service, const char *params);
int NDL_ServiceCallWithCallback(const char *service, const char *params, NDL_Callback cb, void *user_data, int async);
const char *NDL_ServiceGetError(void);
int NDL_UnregisterServiceCallback(NDL_Callback cb);

/* NDL Media */
int NDL_MediaInit(const char *appId);
int NDL_MediaQuit(void);
int NDL_MediaLoad(const char *mediaInfo, void *cb);
int NDL_MediaUnload(void);
int NDL_MediaPlay(void);
int NDL_MediaPause(void);
int NDL_MediaSeekTo(int posMs);
int NDL_MediaSubscribeEvents(void *cb, void *userData);
const char *NDL_MediaGetError(void);

/* Magic Remote / Sensor bridge */
void webos_update_sensors(float gx, float gy, float gz, float ax, float ay, float az, float q0, float q1, float q2, float q3);
void webos_update_pointer(int x, int y);
void webos_set_touch_enabled(int enabled);
int webos_is_touch_enabled(void);
void webos_set_fps_limit(int fps);
int webos_get_fps_limit(void);
void webos_limit_fps(void);

/* LG HAL */
const char *lg_hal_m3g_OpenGLES_getHint(const char *hint);
int lg_hal_m3g_stereo3d_isUserAllowed(void);
int lg_hal_m3g_stereo3d_getModeCount(void);

/* LGNC (NetCast) */
int LGNC_SYSTEM_Initialize(int argc, char **argv, void *cb);
int LGNC_SYSTEM_Finalize(void);
int LGNC_SYSTEM_GetLanguage(char *out);
int LGNC_SYSTEM_GetSaveDirectory(char *out);
int LGNC_SYSTEM_SetResolution(int w, int h);
int LGNC_SYSTEM_GetDisplayId(int *out);
int LGNC_SYSTEM_GetDisplayResolution(int *w, int *h);
int LGNC_SYSTEM_GetCursorPosition(short *x, short *y);
int LGNC_SYSTEM_SetCursorShape(int type, int size, int state);
int LGNC_SYSTEM_SetCustomCursor(const void *cursor_list, int count);
int LGNC_SYSTEM_GetVolume(int *vol);
int LGNC_SYSTEM_SetVolume(int vol);
int LGNC_SYSTEM_GetMute(int *mute);
int LGNC_SYSTEM_SetMute(int mute);
int LGNC_S3D_GetGraphicMode(void *mode);
int LGNC_S3D_GetVideoMode(void *mode);
int LGNC_S3D_SetVideoModeOnly(int mode);
int LGNC_S3D_SetAllMode(int mode);
int LGNC_MEDIA_Initialize(void *cb, int *handle);
int LGNC_MEDIA_Finalize(void);
int LGNC_MEDIA_PlayFile(int handle, const char *path, int loop);
int LGNC_MEDIA_PlayBuffer(unsigned int handle, const void *buf, size_t size);
int LGNC_MEDIA_Stop(unsigned int handle);
int LGNC_DIRECTAUDIO_Open(void *info, int *handle);
int LGNC_DIRECTAUDIO_Close(int handle);
int LGNC_DIRECTAUDIO_Play(int handle, const void *buf, int size);
int LGNC_MRCU_GetDeviceID(int *id);
int LGNC_APPDRM_CheckEncrypted(const char *path, int *encrypted);
int LGNC_APPDRM_open(const char *path, int flags, ...);
int LGNC_APPDRM_read(int fd, void *buf, size_t count);
int LGNC_APPDRM_close(int fd);
int LGNC_IAP_GetAppID(char *out);
int LGNC_IAP_GetDeviceID(char *out);
int LGNC_IAP_GetUserID(char *out);
int LGNC_IAP_CheckPaid(void *a, void *b);
void *LGNC_eglGetDisplay(void *native_display);
int LGNC_eglInitialize(void *dpy, int *major, int *minor);
int LGNC_eglGetConfigs(void *dpy, void **configs, int config_size, int *num_config);
int LGNC_eglChooseConfig(void *dpy, const int *attrib_list, void **configs, int config_size, int *num_config);
int LGNC_eglGetConfigAttrib(void *dpy, void *config, int attribute, int *value);
void *LGNC_eglCreateWindowSurface(void *dpy, void *config, void *win, const int *attrib_list);
void *LGNC_eglCreateContext(void *dpy, void *config, void *share_context, const int *attrib_list);
int LGNC_eglMakeCurrent(void *dpy, void *draw, void *read, void *ctx);
int LGNC_eglQuerySurface(void *dpy, void *surface, int attribute, int *value);
int LGNC_eglSwapBuffers(void *dpy, void *surface);
int LGNC_eglSwapInterval(void *dpy, int interval);
int LGNC_eglDestroySurface(void *dpy, void *surface);
int LGNC_eglDestroyContext(void *dpy, void *ctx);
int LGNC_eglTerminate(void *dpy);
int LGNC_eglGetError(void);
const char *LGNC_eglQueryString(void *dpy, int name);
int LGNC_eglBindAPI(int api);
int LGNC_eglTrue(void);

/* Virtual V4L2 Camera (/dev/video0 -> Android Camera) */
int webos_is_camera_available(void);
void webos_update_camera_frame(const unsigned char *nv21, int w, int h);
int v4l2_open(const char *pathname, int flags, ...);
int v4l2_close(int fd);
int v4l2_ioctl(int fd, unsigned long request, ...);
int v4l2_select(int nfds, void *readfds, void *writefds, void *exceptfds, void *timeout);
void *v4l2_mmap(void *addr, size_t length, int prot, int flags, int fd, long offset);
int v4l2_munmap(void *addr, size_t length);

/* Curl Stubs */
void *curl_easy_init(void);
int curl_easy_setopt(void *curl, int option, ...);
int curl_easy_perform(void *curl);
void curl_easy_cleanup(void *curl);
const char *curl_easy_strerror(int code);
char *curl_easy_escape(void *curl, const char *string, int length);
void curl_free(void *p);
void *curl_slist_append(void *list, const char *string);
void curl_slist_free_all(void *list);
int curl_global_init(long flags);
void curl_global_cleanup(void);

/* JSON-C API implemented with cJSON */
void *json_tokener_parse(const char *str);
void *json_object_object_get(void *jso, const char *key);
void *json_object_array_get_idx(void *jso, int idx);
int json_object_get_boolean(void *jso);
int json_object_put(void *jso);
int json_object_get_int(void *jso);
const char *json_object_get_string(void *jso);
int json_object_array_length(void *jso);
double json_object_get_double(void *jso);
int json_object_get_type(void *jso);

#ifdef __cplusplus
}
#endif

#endif /* WEBOS_BRIDGE_H */
