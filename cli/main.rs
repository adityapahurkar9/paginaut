//! paginaut-cli.exe: Paginaut's command line on Windows. paginaut.exe is a window program, which Windows starts
//! apart from the terminal (the prompt comes back at once, and its output goes nowhere). This console program
//! runs `paginaut.exe --cli …` from its own folder with the terminal's input and output, waits for it, and
//! returns its exit code. The engine stays in paginaut.exe, so this stays small and always matches the app.

use std::process::{exit, Command};

fn main() {
    let dir = std::env::current_exe().ok().and_then(|p| p.parent().map(|d| d.to_path_buf()));
    let Some(app) = dir.map(|d| d.join(if cfg!(windows) { "paginaut.exe" } else { "paginaut" })).filter(|p| p.is_file()) else {
        eprintln!("paginaut-cli: Paginaut isn't installed next to this program (reinstall Paginaut)");
        exit(1);
    };
    #[cfg(windows)]
    let _job = kill_with_us();
    match Command::new(&app).arg("--cli").args(std::env::args_os().skip(1)).status() {
        Ok(s) => exit(s.code().unwrap_or(1)),
        Err(e) => {
            eprintln!("paginaut-cli: couldn't start {}: {e}", app.display());
            exit(1);
        }
    }
}

/// Ctrl+C (or closing the terminal) ends this program; a job object makes Paginaut end with it instead of
/// carrying on unseen. The handle is held until we exit.
#[cfg(windows)]
fn kill_with_us() -> Option<windows_sys::Win32::Foundation::HANDLE> {
    use windows_sys::Win32::System::JobObjects::*;
    use windows_sys::Win32::System::Threading::GetCurrentProcess;
    unsafe {
        let job = CreateJobObjectW(std::ptr::null(), std::ptr::null());
        if job.is_null() {
            return None;
        }
        let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        let ok = SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info as *const _ as *const _, std::mem::size_of_val(&info) as u32);
        // Children of a process in the job are in it too.
        if ok == 0 || AssignProcessToJobObject(job, GetCurrentProcess()) == 0 {
            return None;
        }
        Some(job)
    }
}
