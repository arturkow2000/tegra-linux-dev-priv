fn main() {
    // the EGL proxy links against it and needs the SONAME, not a path
    println!("cargo:rustc-cdylib-link-arg=-Wl,-soname,libnvhook.so");
}
