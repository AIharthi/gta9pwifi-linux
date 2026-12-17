use crate::innertube::StreamQuality;
use crate::proxy::StreamProxy;
use libc::{c_char, c_double, c_int, c_void};
use std::ffi::{CStr, CString};
use std::ptr;
use std::sync::{Arc, Mutex};

const MPV_FORMAT_FLAG: c_int = 3;
const MPV_FORMAT_DOUBLE: c_int = 5;
const MPV_FORMAT_NODE: c_int = 6;
const MPV_FORMAT_NODE_ARRAY: c_int = 7;

#[repr(C)]
union MpvNodeUnion {
    string: *mut c_char,
    flag: c_int,
    int64: i64,
    double_: c_double,
    list: *mut MpvNodeList,
}

#[repr(C)]
struct MpvNode {
    u: MpvNodeUnion,
    format: c_int,
}

#[repr(C)]
struct MpvNodeList {
    num: c_int,
    values: *mut MpvNode,
    keys: *mut *mut c_char,
}

const MPV_RENDER_PARAM_INVALID: c_int = 0;
const MPV_RENDER_PARAM_API_TYPE: c_int = 1;
const MPV_RENDER_PARAM_OPENGL_INIT_PARAMS: c_int = 2;
const MPV_RENDER_PARAM_OPENGL_FBO: c_int = 3;
const MPV_RENDER_PARAM_FLIP_Y: c_int = 4;

const GL_FRAMEBUFFER_BINDING: u32 = 0x8CA6;

#[repr(C)]
struct MpvHandle {
    _private: [u8; 0],
}

#[repr(C)]
struct MpvRenderContext {
    _private: [u8; 0],
}

#[repr(C)]
struct MpvRenderParam {
    type_: c_int,
    data: *mut c_void,
}

#[repr(C)]
struct MpvOpenglInitParams {
    get_proc_address: Option<unsafe extern "C" fn(*mut c_void, *const c_char) -> *mut c_void>,
    get_proc_address_ctx: *mut c_void,
}

#[repr(C)]
struct MpvOpenglFbo {
    fbo: c_int,
    w: c_int,
    h: c_int,
    internal_format: c_int,
}

extern "C" {
    fn mpv_create() -> *mut MpvHandle;
    fn mpv_initialize(ctx: *mut MpvHandle) -> c_int;
    fn mpv_terminate_destroy(ctx: *mut MpvHandle);
    fn mpv_set_option_string(
        ctx: *mut MpvHandle,
        name: *const c_char,
        data: *const c_char,
    ) -> c_int;
    fn mpv_set_property_string(
        ctx: *mut MpvHandle,
        name: *const c_char,
        data: *const c_char,
    ) -> c_int;
    fn mpv_set_property(
        ctx: *mut MpvHandle,
        name: *const c_char,
        format: c_int,
        data: *mut c_void,
    ) -> c_int;
    fn mpv_get_property(
        ctx: *mut MpvHandle,
        name: *const c_char,
        format: c_int,
        data: *mut c_void,
    ) -> c_int;
    fn mpv_command(ctx: *mut MpvHandle, args: *const *const c_char) -> c_int;

    fn mpv_render_context_create(
        res: *mut *mut MpvRenderContext,
        mpv: *mut MpvHandle,
        params: *mut MpvRenderParam,
    ) -> c_int;
    fn mpv_render_context_set_update_callback(
        ctx: *mut MpvRenderContext,
        callback: Option<unsafe extern "C" fn(*mut c_void)>,
        callback_ctx: *mut c_void,
    );
    fn mpv_render_context_render(
        ctx: *mut MpvRenderContext,
        params: *mut MpvRenderParam,
    ) -> c_int;
    fn mpv_render_context_free(ctx: *mut MpvRenderContext);

    fn eglGetProcAddress(procname: *const c_char) -> *mut c_void;
    fn glGetIntegerv(pname: u32, data: *mut c_int);
}

unsafe extern "C" fn get_proc_address_cb(
    _ctx: *mut c_void,
    name: *const c_char,
) -> *mut c_void {
    eglGetProcAddress(name)
}

unsafe extern "C" fn render_update_cb(ctx: *mut c_void) {
    if ctx.is_null() {
        return;
    }
    let cb = &*(ctx as *const Arc<dyn Fn() + Send + Sync>);
    cb();
}

pub fn current_fbo() -> i32 {
    let mut fbo: c_int = 0;
    unsafe {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &mut fbo);
    }
    fbo
}

struct MpvInner {
    handle: *mut MpvHandle,
    render_ctx: *mut MpvRenderContext,
    update_cb_ptr: *mut Arc<dyn Fn() + Send + Sync>,
}

unsafe impl Send for MpvInner {}

pub struct MpvPlayer {
    inner: Mutex<MpvInner>,
    proxy: StreamProxy,
}

impl MpvPlayer {
    pub fn new() -> Result<Self, String> {
        let proxy = StreamProxy::start()?;
        unsafe {
            let c_locale = CString::new("C").unwrap();
            libc::setlocale(libc::LC_NUMERIC, c_locale.as_ptr());
            let handle = mpv_create();
            if handle.is_null() {
                return Err("mpv_create failed".to_string());
            }

            let opts = [
                ("vo", "libmpv"),
                ("hwdec", "no"),
                ("profile", "fast"),
                ("scale", "bilinear"),
                ("cscale", "bilinear"),
                ("dscale", "bilinear"),
                ("dither-depth", "no"),
                ("deband", "no"),
                ("correct-downscaling", "no"),
                ("sigmoid-upscaling", "no"),
                ("interpolation", "no"),
                ("vd-lavc-threads", "4"),
                ("vd-lavc-fast", "yes"),
                ("vd-lavc-skiploopfilter", "nonref"),
                ("framedrop", "vo"),
                ("cache", "yes"),
                ("demuxer-max-bytes", "20MiB"),
                ("demuxer-max-back-bytes", "6MiB"),
                ("network-timeout", "15"),
                ("stream-lavf-o", "reconnect=1,reconnect_streamed=1,reconnect_delay_max=5"),
                ("audio-channels", "stereo"),
                ("ao", "pipewire,pulse,alsa"),
                ("ytdl", "no"),
                ("keep-open", "no"),
                ("msg-level", "all=warn"),
            ];
            for (k, v) in opts {
                let ck = CString::new(k).unwrap();
                let cv = CString::new(v).unwrap();
                mpv_set_option_string(handle, ck.as_ptr(), cv.as_ptr());
            }

            let rc = mpv_initialize(handle);
            if rc < 0 {
                mpv_terminate_destroy(handle);
                return Err(format!("mpv_initialize failed: {rc}"));
            }

            Ok(Self {
                inner: Mutex::new(MpvInner {
                    handle,
                    render_ctx: ptr::null_mut(),
                    update_cb_ptr: ptr::null_mut(),
                }),
                proxy,
            })
        }
    }

    pub fn init_gl_render<F>(&self, on_update: F) -> Result<(), String>
    where
        F: Fn() + Send + Sync + 'static,
    {
        let mut guard = self.inner.lock().unwrap();
        if !guard.render_ctx.is_null() {
            return Ok(());
        }

        let api_type = CString::new("opengl").unwrap();
        let mut init_params = MpvOpenglInitParams {
            get_proc_address: Some(get_proc_address_cb),
            get_proc_address_ctx: ptr::null_mut(),
        };
        let mut params = [
            MpvRenderParam {
                type_: MPV_RENDER_PARAM_API_TYPE,
                data: api_type.as_ptr() as *mut c_void,
            },
            MpvRenderParam {
                type_: MPV_RENDER_PARAM_OPENGL_INIT_PARAMS,
                data: &mut init_params as *mut MpvOpenglInitParams as *mut c_void,
            },
            MpvRenderParam {
                type_: MPV_RENDER_PARAM_INVALID,
                data: ptr::null_mut(),
            },
        ];

        let mut render_ctx: *mut MpvRenderContext = ptr::null_mut();
        let rc = unsafe {
            mpv_render_context_create(&mut render_ctx, guard.handle, params.as_mut_ptr())
        };
        if rc < 0 || render_ctx.is_null() {
            return Err(format!("mpv_render_context_create failed: {rc}"));
        }

        let arc_cb: Arc<dyn Fn() + Send + Sync> = Arc::new(on_update);
        let boxed = Box::into_raw(Box::new(arc_cb));
        unsafe {
            mpv_render_context_set_update_callback(
                render_ctx,
                Some(render_update_cb),
                boxed as *mut c_void,
            );
        }
        guard.render_ctx = render_ctx;
        guard.update_cb_ptr = boxed;
        Ok(())
    }

    pub fn render(&self, fbo: i32, w: i32, h: i32) {
        let guard = self.inner.lock().unwrap();
        if guard.render_ctx.is_null() {
            return;
        }
        let mut fbo_param = MpvOpenglFbo {
            fbo,
            w,
            h,
            internal_format: 0,
        };
        let mut flip_y: c_int = 1;
        let mut params = [
            MpvRenderParam {
                type_: MPV_RENDER_PARAM_OPENGL_FBO,
                data: &mut fbo_param as *mut MpvOpenglFbo as *mut c_void,
            },
            MpvRenderParam {
                type_: MPV_RENDER_PARAM_FLIP_Y,
                data: &mut flip_y as *mut c_int as *mut c_void,
            },
            MpvRenderParam {
                type_: MPV_RENDER_PARAM_INVALID,
                data: ptr::null_mut(),
            },
        ];
        unsafe {
            mpv_render_context_render(guard.render_ctx, params.as_mut_ptr());
        }
    }

    pub fn free_render(&self) {
        let mut guard = self.inner.lock().unwrap();
        unsafe {
            if !guard.render_ctx.is_null() {
                mpv_render_context_set_update_callback(guard.render_ctx, None, ptr::null_mut());
                mpv_render_context_free(guard.render_ctx);
                guard.render_ctx = ptr::null_mut();
            }
            if !guard.update_cb_ptr.is_null() {
                drop(Box::from_raw(guard.update_cb_ptr));
                guard.update_cb_ptr = ptr::null_mut();
            }
        }
    }

    pub fn load_stream(&self, stream: &StreamQuality, start_sec: f64) {
        let local_video = if stream.is_hls {
            stream.video_url.clone()
        } else {
            self.proxy.register(
                stream.video_url.clone(),
                stream.user_agent.clone(),
                stream.video_len,
            )
        };
        let local_audio = stream.audio_url.as_ref().map(|a| {
            self.proxy
                .register(a.clone(), stream.user_agent.clone(), stream.audio_len)
        });

        let guard = self.inner.lock().unwrap();
        unsafe {
            self.set_str_locked(guard.handle, "user-agent", &stream.user_agent);
            if start_sec > 1.0 {
                self.set_str_locked(guard.handle, "start", &format!("{start_sec:.2}"));
            } else {
                self.set_str_locked(guard.handle, "start", "none");
            }
            self.set_str_locked(guard.handle, "pause", "no");

            let af_name = CString::new("audio-files").unwrap();
            if let Some(ref audio) = local_audio {
                let c_audio = CString::new(audio.as_str()).unwrap();
                let mut elem = MpvNode {
                    u: MpvNodeUnion {
                        string: c_audio.as_ptr() as *mut c_char,
                    },
                    format: 1, // MPV_FORMAT_STRING
                };
                let mut list = MpvNodeList {
                    num: 1,
                    values: &mut elem,
                    keys: ptr::null_mut(),
                };
                let mut node = MpvNode {
                    u: MpvNodeUnion { list: &mut list },
                    format: MPV_FORMAT_NODE_ARRAY,
                };
                let rc = mpv_set_property(
                    guard.handle,
                    af_name.as_ptr(),
                    MPV_FORMAT_NODE,
                    &mut node as *mut MpvNode as *mut c_void,
                );
                if rc < 0 {
                    eprintln!("mpv set audio-files failed: {rc}");
                }
            } else {
                let mut list = MpvNodeList {
                    num: 0,
                    values: ptr::null_mut(),
                    keys: ptr::null_mut(),
                };
                let mut node = MpvNode {
                    u: MpvNodeUnion { list: &mut list },
                    format: MPV_FORMAT_NODE_ARRAY,
                };
                let rc = mpv_set_property(
                    guard.handle,
                    af_name.as_ptr(),
                    MPV_FORMAT_NODE,
                    &mut node as *mut MpvNode as *mut c_void,
                );
                if rc < 0 {
                    eprintln!("mpv clear audio-files failed: {rc}");
                }
            }

            let cmd = CString::new("loadfile").unwrap();
            let url = CString::new(local_video.as_str()).unwrap();
            let rep = CString::new("replace").unwrap();
            let args = [cmd.as_ptr(), url.as_ptr(), rep.as_ptr(), ptr::null()];
            let rc = mpv_command(guard.handle, args.as_ptr());
            if rc < 0 {
                eprintln!("mpv loadfile failed: {rc}");
            }
        }
    }

    pub fn stop(&self) {
        let guard = self.inner.lock().unwrap();
        let cmd = CString::new("stop").unwrap();
        let args = [cmd.as_ptr(), ptr::null()];
        unsafe {
            mpv_command(guard.handle, args.as_ptr());
        }
    }

    pub fn toggle_pause(&self) {
        let paused = self.is_paused();
        self.set_pause(!paused);
    }

    pub fn set_pause(&self, pause: bool) {
        let guard = self.inner.lock().unwrap();
        let name = CString::new("pause").unwrap();
        let mut flag: c_int = if pause { 1 } else { 0 };
        unsafe {
            mpv_set_property(
                guard.handle,
                name.as_ptr(),
                MPV_FORMAT_FLAG,
                &mut flag as *mut c_int as *mut c_void,
            );
        }
    }

    pub fn seek_relative(&self, delta_sec: f64) {
        let guard = self.inner.lock().unwrap();
        let cmd = CString::new("seek").unwrap();
        let val = CString::new(format!("{delta_sec:.1}")).unwrap();
        let mode = CString::new("relative").unwrap();
        let args = [cmd.as_ptr(), val.as_ptr(), mode.as_ptr(), ptr::null()];
        unsafe {
            mpv_command(guard.handle, args.as_ptr());
        }
    }

    pub fn seek_absolute(&self, sec: f64) {
        let guard = self.inner.lock().unwrap();
        let cmd = CString::new("seek").unwrap();
        let val = CString::new(format!("{sec:.2}")).unwrap();
        let mode = CString::new("absolute").unwrap();
        let args = [cmd.as_ptr(), val.as_ptr(), mode.as_ptr(), ptr::null()];
        unsafe {
            mpv_command(guard.handle, args.as_ptr());
        }
    }

    pub fn set_speed(&self, speed: f64) {
        let guard = self.inner.lock().unwrap();
        let name = CString::new("speed").unwrap();
        let mut val: c_double = speed;
        unsafe {
            mpv_set_property(
                guard.handle,
                name.as_ptr(),
                MPV_FORMAT_DOUBLE,
                &mut val as *mut c_double as *mut c_void,
            );
        }
    }

    pub fn set_cool_mode(&self, cool: bool) {
        let guard = self.inner.lock().unwrap();
        unsafe {
            self.set_str_locked(
                guard.handle,
                "vd-lavc-skiploopfilter",
                if cool { "nonref" } else { "default" },
            );
            self.set_str_locked(guard.handle, "vd-lavc-fast", if cool { "yes" } else { "no" });
        }
    }

    pub fn time_pos(&self) -> f64 {
        self.get_double("time-pos").unwrap_or(0.0)
    }

    pub fn duration(&self) -> f64 {
        self.get_double("duration").unwrap_or(0.0)
    }

    pub fn is_paused(&self) -> bool {
        self.get_flag("pause").unwrap_or(false)
    }

    pub fn is_idle(&self) -> bool {
        self.get_flag("core-idle").unwrap_or(true)
    }

    fn get_double(&self, prop: &str) -> Option<f64> {
        let guard = self.inner.lock().unwrap();
        let name = CString::new(prop).unwrap();
        let mut val: c_double = 0.0;
        let rc = unsafe {
            mpv_get_property(
                guard.handle,
                name.as_ptr(),
                MPV_FORMAT_DOUBLE,
                &mut val as *mut c_double as *mut c_void,
            )
        };
        if rc >= 0 {
            Some(val)
        } else {
            None
        }
    }

    fn get_flag(&self, prop: &str) -> Option<bool> {
        let guard = self.inner.lock().unwrap();
        let name = CString::new(prop).unwrap();
        let mut val: c_int = 0;
        let rc = unsafe {
            mpv_get_property(
                guard.handle,
                name.as_ptr(),
                MPV_FORMAT_FLAG,
                &mut val as *mut c_int as *mut c_void,
            )
        };
        if rc >= 0 {
            Some(val != 0)
        } else {
            None
        }
    }

    unsafe fn set_str_locked(&self, handle: *mut MpvHandle, key: &str, val: &str) {
        let ck = CString::new(key).unwrap();
        let cv = CString::new(val).unwrap();
        mpv_set_property_string(handle, ck.as_ptr(), cv.as_ptr());
    }
}

impl Drop for MpvPlayer {
    fn drop(&mut self) {
        self.free_render();
        let mut guard = self.inner.lock().unwrap();
        unsafe {
            if !guard.handle.is_null() {
                mpv_terminate_destroy(guard.handle);
                guard.handle = ptr::null_mut();
            }
        }
    }
}

#[allow(dead_code)]
fn _unused_cstr_check(_p: *const c_char) -> &'static str {
    unsafe { CStr::from_ptr(_p).to_str().unwrap_or("") }
}
