// SPDX-License-Identifier: LGPL-3.0-or-later
//
// Copyright (c) Radxa Computer (Shenzhen) Co., Ltd.
// Copyright (c) Jiali Chen <chenjiali@radxa.com>

use crate::adc;
use crate::cli::Cli;
use crate::client::{
    reboot_request, BoardBinaryUpload, BoardBytesRequest, BoardBytesResponse, BoardClient,
    BoardRequest, BoardTarget, BoardTransport,
};
use crate::discovery::{self, DiscoveryBackend, SystemDiscovery};
use crate::json_contract::{parse_envelope, render_failure, EnvelopeError, JsonError, JSON_SCHEMA};
use crate::tui;
use anyhow::Result;
use clap::{error::ErrorKind, Parser};
use reqwest::Method;
use serde::Serialize;
use serde_json::{json, Value};
use std::cell::{Cell, RefCell};
use std::ffi::OsString;
use std::fs::File;
use std::io::{self, Write};
use std::path::Path;
use std::time::Duration;

const ADC_RECORD_USAGE: &str = "usage: radxa-linkr-debuggerctl adc record OUTPUT_PATH [MAX_SAMPLES] [--rate-hz HZ] (HZ: 1..=250; default: 250)";

fn version() -> &'static str {
    env!("CARGO_PKG_VERSION")
}

#[derive(Serialize, Debug)]
struct DoctorResult {
    schema: &'static str,
    ok: bool,
    command: &'static str,
    cli_version: &'static str,
    base_url: String,
    probe_ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    status: Option<Value>,
    #[serde(skip_serializing_if = "Option::is_none")]
    status_text: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<JsonError>,
}

pub trait TuiRunner {
    fn run_tui(
        &self,
        target: &BoardTarget,
        timeout: Duration,
        stdout: &mut dyn Write,
        stderr: &mut dyn Write,
    ) -> Result<u8>;
}

pub struct DefaultTuiRunner;

impl TuiRunner for DefaultTuiRunner {
    fn run_tui(
        &self,
        target: &BoardTarget,
        timeout: Duration,
        _stdout: &mut dyn Write,
        _stderr: &mut dyn Write,
    ) -> Result<u8> {
        let client = BoardClient::from_target(target, timeout)?;
        tui::run_tui(client, target.base_url.clone(), timeout)
    }
}

trait DesktopLauncher {
    fn ensure(&self, target: Option<&BoardTarget>) -> Result<()>;
}

struct SystemDesktopLauncher;

impl DesktopLauncher for SystemDesktopLauncher {
    fn ensure(&self, target: Option<&BoardTarget>) -> Result<()> {
        crate::desktop::ensure_desktop(target.map(|target| target.base_url.as_str()))
    }
}

struct DesktopSession<'a> {
    launcher: &'a dyn DesktopLauncher,
    target: &'a BoardTarget,
    attempted: Cell<bool>,
    warning: RefCell<Option<String>>,
}

impl<'a> DesktopSession<'a> {
    fn new(launcher: &'a dyn DesktopLauncher, target: &'a BoardTarget) -> Self {
        Self {
            launcher,
            target,
            attempted: Cell::new(false),
            warning: RefCell::new(None),
        }
    }

    fn ensure(&self) {
        if self.attempted.replace(true) {
            return;
        }
        *self.warning.borrow_mut() = self
            .launcher
            .ensure(Some(self.target))
            .err()
            .map(|error| format!("{error:#}"));
    }

    fn write_warning(&self, stderr: &mut dyn Write) -> Result<()> {
        if let Some(error) = self.warning.borrow_mut().take() {
            writeln!(
                stderr,
                "Linkr desktop unavailable: {error}; continuing with the board command without changing the desktop service"
            )?;
        }
        Ok(())
    }
}

struct DesktopClient<'a, 'b, TClient> {
    client: &'b TClient,
    desktop: &'b DesktopSession<'a>,
}

impl<TClient: BoardTransport> BoardTransport for DesktopClient<'_, '_, TClient> {
    fn send_text(&self, request: BoardRequest) -> Result<String> {
        self.desktop.ensure();
        self.client.send_text(request)
    }

    fn upload_binary(&self, request: BoardBinaryUpload) -> Result<String> {
        self.desktop.ensure();
        self.client.upload_binary(request)
    }

    fn send_bytes(&self, request: BoardBytesRequest) -> Result<BoardBytesResponse> {
        self.desktop.ensure();
        self.client.send_bytes(request)
    }

    fn base_url(&self) -> &str {
        self.client.base_url()
    }

    fn target(&self) -> BoardTarget {
        self.client.target()
    }

    fn send_reboot(&self) -> Result<Option<String>> {
        self.desktop.ensure();
        self.client.send_reboot()
    }

    fn config_show(&self) -> Result<crate::persistent_config::PersistentConfigResponse> {
        self.desktop.ensure();
        self.client.config_show()
    }

    fn config_save(
        &self,
        items: &[crate::persistent_config::ConfigItemId],
        confirm: bool,
    ) -> Result<crate::persistent_config::PersistentConfigResponse> {
        self.desktop.ensure();
        self.client.config_save(items, confirm)
    }

    fn config_clear(&self) -> Result<crate::persistent_config::PersistentConfigResponse> {
        self.desktop.ensure();
        self.client.config_clear()
    }
}

fn ensure_direct_desktop(desktop: Option<&DesktopSession>, stderr: &mut dyn Write) -> Result<()> {
    if let Some(desktop) = desktop {
        desktop.ensure();
        desktop.write_warning(stderr)?;
    }
    Ok(())
}

pub fn run<I, T>(args: I) -> Result<u8>
where
    I: IntoIterator<Item = T>,
    T: Into<OsString> + Clone,
{
    let stdout = io::stdout();
    let stderr = io::stderr();
    let mut stdout = stdout.lock();
    let mut stderr = stderr.lock();
    run_with_io(args, &mut stdout, &mut stderr)
}

fn run_with_io<I, T>(args: I, stdout: &mut dyn Write, stderr: &mut dyn Write) -> Result<u8>
where
    I: IntoIterator<Item = T>,
    T: Into<OsString> + Clone,
{
    run_with_io_and_desktop(args, stdout, stderr, &SystemDesktopLauncher)
}

fn run_with_io_and_desktop<I, T>(
    args: I,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
    desktop_launcher: &impl DesktopLauncher,
) -> Result<u8>
where
    I: IntoIterator<Item = T>,
    T: Into<OsString> + Clone,
{
    let cli = match Cli::try_parse_from(args) {
        Ok(cli) => cli,
        Err(err) => {
            let code = if err.kind() == ErrorKind::DisplayHelp {
                0
            } else {
                2
            };
            if err.kind() == ErrorKind::DisplayHelp {
                write_usage(stderr)?;
            } else {
                write!(stderr, "{err}")?;
            }
            return Ok(code);
        }
    };

    // A present non-UTF-8 value is invalid, not permission to start discovery.
    // An explicit URL still takes precedence over this invalid/empty value.
    let env_url =
        std::env::var_os("LINKR_BOARD_URL").map(|value| value.into_string().unwrap_or_default());
    run_cli_with_io(
        cli,
        env_url.as_deref(),
        &SystemDiscovery,
        desktop_launcher,
        |target, timeout| BoardClient::from_target(target, timeout),
        &DefaultTuiRunner,
        (stdout, stderr),
    )
}

fn run_cli_with_io<TClient: BoardTransport>(
    cli: Cli,
    env_url: Option<&str>,
    backend: &impl DiscoveryBackend,
    desktop_launcher: &impl DesktopLauncher,
    make_client: impl FnOnce(&BoardTarget, Duration) -> Result<TClient>,
    tui_runner: &impl TuiRunner,
    (stdout, stderr): (&mut dyn Write, &mut dyn Write),
) -> Result<u8> {
    if let Some(code) = execute_local(&cli, stdout, stderr)? {
        return Ok(code);
    }
    if cli.command_args.first().map(String::as_str) == Some("discover") {
        return crate::discovery_command::run(&cli, backend, stdout, stderr);
    }
    let command = prepare_command(&cli, stdout, stderr)?;
    if let PreparedCommand::Finished(code) = command {
        return Ok(code);
    }
    let target = match discovery::resolve_target(&cli, env_url, backend) {
        Ok(target) => target,
        Err(failure) if cli.desktop && failure.error.code == "device_not_found" => {
            desktop_launcher.ensure(None)?;
            return Ok(0);
        }
        Err(failure) => {
            return crate::discovery_command::write_resolution_error(
                &failure,
                command_name(&cli.command_args),
                cli.json,
                stdout,
                stderr,
            );
        }
    };
    if cli.desktop {
        desktop_launcher.ensure(Some(&target))?;
        return Ok(0);
    }

    let client = make_client(&target, cli.timeout)?;
    let desktop = DesktopSession::new(desktop_launcher, &target);
    let client = DesktopClient {
        client: &client,
        desktop: &desktop,
    };
    let result = execute_prepared(
        &cli,
        command,
        &client,
        tui_runner,
        Some(&desktop),
        &mut *stdout,
        &mut *stderr,
    );
    desktop.write_warning(&mut *stderr)?;
    result
}

fn execute_local(cli: &Cli, stdout: &mut dyn Write, stderr: &mut dyn Write) -> Result<Option<u8>> {
    if cli.version {
        if cli.json {
            write_json(
                stdout,
                &json!({
                    "schema": JSON_SCHEMA,
                    "ok": true,
                    "command": "version",
                    "version": version(),
                }),
            )?;
        } else {
            writeln!(stdout, "radxa-linkr-debuggerctl {}", version())?;
        }
        return Ok(Some(0));
    }

    if !cli.desktop && cli.command_args.is_empty() && (cli.raw || cli.json) {
        return missing_command(cli.json, stdout, stderr).map(Some);
    }

    if cli.raw {
        return unsupported_raw(cli.json, stdout, stderr).map(Some);
    }
    Ok(None)
}

#[cfg(test)]
fn execute_with_io<TClient: BoardTransport, TTui: TuiRunner>(
    cli: Cli,
    client: &TClient,
    tui_runner: &TTui,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8> {
    execute_with_io_and_desktop(cli, client, tui_runner, None, stdout, stderr)
}

#[cfg(test)]
fn execute_with_io_and_desktop<TClient: BoardTransport, TTui: TuiRunner>(
    cli: Cli,
    client: &TClient,
    tui_runner: &TTui,
    desktop: Option<&DesktopSession>,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8> {
    if let Some(code) = execute_local(&cli, stdout, stderr)? {
        return Ok(code);
    }
    let command = prepare_command(&cli, stdout, stderr)?;
    execute_prepared(&cli, command, client, tui_runner, desktop, stdout, stderr)
}

enum PreparedCommand {
    Finished(u8),
    Tui,
    Desktop,
    Doctor,
    Reboot,
    Task(crate::task_command::PreparedTask),
    Config(crate::config_command::ConfigCommand),
    Net(crate::net_command::NetCommand),
    AdcRecord(AdcRecordArgs),
    OtaUpload(BoardBinaryUpload),
    Test(crate::test::PreparedTest),
    AdcRead {
        request: BoardRequest,
        verbose: bool,
    },
    Standard(BoardRequest),
}

fn local_command_error(
    cli: &Cli,
    command: &str,
    code: &str,
    message: &str,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<PreparedCommand> {
    if cli.json {
        write_json_error(stdout, command, code, message)?;
    } else {
        writeln!(stderr, "{message}")?;
    }
    Ok(PreparedCommand::Finished(2))
}

// Parse/build each command exactly once, before target discovery, desktop
// startup, or any board I/O. Prepared file inputs survive until execution.
fn prepare_command(
    cli: &Cli,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<PreparedCommand> {
    if cli.command_args.is_empty() {
        return Ok(if cli.desktop {
            PreparedCommand::Desktop
        } else {
            PreparedCommand::Tui
        });
    }
    if cli.command_args.first().map(String::as_str) == Some("doctor") {
        if cli.command_args.len() != 1 {
            return local_command_error(
                cli,
                "doctor",
                "usage",
                "usage: radxa-linkr-debuggerctl doctor",
                stdout,
                stderr,
            );
        }
        return Ok(PreparedCommand::Doctor);
    }

    if cli.command_args.first().map(String::as_str) == Some("reboot") {
        if cli.command_args.len() != 1 {
            return local_command_error(
                cli,
                "reboot",
                "usage",
                "usage: radxa-linkr-debuggerctl reboot",
                stdout,
                stderr,
            );
        }
        return Ok(PreparedCommand::Reboot);
    }

    if cli.command_args.first().map(String::as_str) == Some("task") {
        return match crate::task_command::prepare(&cli.command_args) {
            Ok(crate::task_command::PreparedTask::Command(
                crate::task_parse::TaskCommand::Help,
            )) => {
                writeln!(stdout, "{}", crate::task_parse::TASK_USAGE)?;
                Ok(PreparedCommand::Finished(0))
            }
            Ok(command) => Ok(PreparedCommand::Task(command)),
            Err((action, error)) => {
                let code = crate::task_command::TaskCommandIo::new(cli.json, stdout, stderr)
                    .failure(action, &error, 2)?;
                Ok(PreparedCommand::Finished(code))
            }
        };
    }

    if cli.command_args.first().map(String::as_str) == Some("config") {
        return match crate::config_command::parse(&cli.command_args) {
            Ok(command) => Ok(PreparedCommand::Config(command)),
            Err(message) => local_command_error(cli, "config", "usage", &message, stdout, stderr),
        };
    }

    if matches!(
        cli.command_args.first().map(String::as_str),
        Some("ip") | Some("net")
    ) {
        return match crate::net_command::parse(&cli.command_args) {
            Ok(command) => Ok(PreparedCommand::Net(command)),
            Err(message) => local_command_error(cli, "net", "usage", &message, stdout, stderr),
        };
    }

    let adc_read_command = is_adc_read_command(&cli.command_args);
    let adc_verbose = adc_read_command
        && (cli.verbose
            || has_arg(&cli.command_args, "-v")
            || has_arg(&cli.command_args, "--verbose"));

    let mut wire_args = cli.command_args.clone();
    if cli.verbose
        && !cli.json
        && !adc_read_command
        && !has_arg(&wire_args, "-v")
        && !has_arg(&wire_args, "--verbose")
    {
        wire_args.push("-v".to_string());
    }
    if (cli.json || adc_read_command) && !has_arg(&wire_args, "--json") {
        wire_args.push("--json".to_string());
    }

    if is_adc_record_command(&cli.command_args) {
        return match parse_adc_record_args(&strip_passthrough_flags(&cli.command_args)) {
            Ok(command) => Ok(PreparedCommand::AdcRecord(command)),
            Err(message) => local_command_error(cli, "adc", "usage", &message, stdout, stderr),
        };
    }

    if is_ota_upload_command(&cli.command_args) {
        let cleaned = strip_passthrough_flags(&cli.command_args);
        if cleaned.len() != 3 {
            return local_command_error(
                cli,
                "ota",
                "usage",
                "usage: radxa-linkr-debuggerctl ota upload PATH",
                stdout,
                stderr,
            );
        }
        return match prepare_ota_upload(&cleaned[2]) {
            Ok(upload) => Ok(PreparedCommand::OtaUpload(upload)),
            Err(message) => {
                local_command_error(cli, "ota", "invalid_file", &message, stdout, stderr)
            }
        };
    }

    if is_test_command(&cli.command_args) {
        return Ok(
            match crate::test::prepare(&cli.command_args, cli.json, cli.verbose, (stdout, stderr))?
            {
                Some(command) => PreparedCommand::Test(command),
                None => PreparedCommand::Finished(2),
            },
        );
    }

    let request = match request_from_args(&wire_args) {
        Ok(request) => request,
        Err(err) => {
            return local_command_error(
                cli,
                command_name(&cli.command_args),
                "usage",
                &err,
                stdout,
                stderr,
            );
        }
    };

    if adc_read_command {
        return Ok(PreparedCommand::AdcRead {
            request,
            verbose: adc_verbose,
        });
    }

    Ok(PreparedCommand::Standard(request))
}

fn execute_prepared<TClient: BoardTransport, TTui: TuiRunner>(
    cli: &Cli,
    command: PreparedCommand,
    client: &TClient,
    tui_runner: &TTui,
    desktop: Option<&DesktopSession>,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8> {
    match command {
        PreparedCommand::Finished(code) => Ok(code),
        PreparedCommand::Desktop => ensure_direct_desktop(desktop, stderr).map(|()| 0),
        PreparedCommand::Tui => {
            ensure_direct_desktop(desktop, stderr)?;
            tui_runner.run_tui(&client.target(), cli.timeout, stdout, stderr)
        }
        PreparedCommand::Doctor => run_doctor(client, cli.json, stdout, stderr),
        PreparedCommand::Reboot => run_reboot(client, cli.json, stdout, stderr),
        PreparedCommand::Task(command) => crate::task_command::run_prepared(
            client,
            command,
            crate::task_command::TaskCommandIo::new(cli.json, stdout, stderr),
        ),
        PreparedCommand::Config(command) => {
            crate::config_command::run_prepared(client, command, cli.json, stdout, stderr)
        }
        PreparedCommand::Net(command) => {
            crate::net_command::run_prepared(client, command, cli.json, stdout, stderr)
        }
        PreparedCommand::AdcRecord(command) => run_adc_record_prepared(
            client.target(),
            cli.timeout,
            command,
            stdout,
            stderr,
            |stderr| ensure_direct_desktop(desktop, stderr),
        ),
        PreparedCommand::OtaUpload(upload) => {
            run_ota_upload(client, upload, cli.json, stdout, stderr)
        }
        PreparedCommand::Test(command) => crate::test::run_prepared(
            command,
            client.target(),
            cli.timeout,
            (stdout, stderr),
            |stderr| ensure_direct_desktop(desktop, stderr),
        ),
        PreparedCommand::AdcRead { request, verbose } => {
            run_adc(client, request, cli.json, verbose, stdout, stderr)
        }
        PreparedCommand::Standard(request) => run_standard(
            client,
            command_name(&cli.command_args),
            request,
            cli.json,
            stdout,
            stderr,
        ),
    }
}

fn run_standard<TClient>(
    client: &TClient,
    command: &str,
    request: BoardRequest,
    json_output: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8>
where
    TClient: BoardTransport,
{
    let output = match client.send_text(request) {
        Ok(output) => output,
        Err(err) => {
            if json_output {
                write_json_error(stdout, command, "transport_error", &err.to_string())?;
            } else {
                writeln!(stderr, "{err}")?;
            }
            return Ok(1);
        }
    };

    finish_standard(command, output, json_output, stdout)
}

fn finish_standard(
    command: &str,
    output: String,
    json_output: bool,
    stdout: &mut dyn Write,
) -> Result<u8> {
    if json_output || looks_like_json(&output) {
        match parse_envelope(&output, true) {
            Ok(envelope) => {
                writeln!(stdout, "{}", output.trim())?;
                return Ok(if envelope.ok == Some(false) { 1 } else { 0 });
            }
            Err(err) => {
                write_json_error(stdout, command, "invalid_json", &err.to_string())?;
                return Ok(1);
            }
        }
    }

    if !output.trim().is_empty() {
        writeln!(stdout, "{}", output.trim())?;
    }
    Ok(0)
}

fn run_reboot<TClient>(
    client: &TClient,
    json_output: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8>
where
    TClient: BoardTransport,
{
    match client.send_reboot() {
        Ok(Some(output)) => finish_standard("reboot", output, json_output, stdout),
        Ok(None) => {
            if json_output {
                write_json(
                    stdout,
                    &json!({
                        "schema": JSON_SCHEMA,
                        "ok": true,
                        "command": "reboot",
                        "accepted": true,
                        "mode": "normal",
                        "rom_bootsel": false,
                    }),
                )?;
            } else {
                writeln!(
                    stdout,
                    "reboot accepted: normal cold restart (not ROM BOOTSEL)"
                )?;
            }
            Ok(0)
        }
        Err(err) => {
            if json_output {
                write_json_error(stdout, "reboot", "transport_error", &err.to_string())?;
            } else {
                writeln!(stderr, "{err}")?;
            }
            Ok(1)
        }
    }
}

fn run_adc<TClient>(
    client: &TClient,
    request: BoardRequest,
    json_output: bool,
    verbose: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8>
where
    TClient: BoardTransport,
{
    let output = match client.send_text(request) {
        Ok(output) => output,
        Err(err) => {
            if json_output {
                write_json_error(stdout, "adc", "transport_error", &err.to_string())?;
            } else {
                writeln!(stderr, "{err}")?;
            }
            return Ok(1);
        }
    };

    if json_output {
        match adc::write_json(&output, "adc") {
            Ok(body) => {
                writeln!(stdout, "{body}")?;
                return Ok(
                    if parse_envelope(&output, true).ok().and_then(|env| env.ok) == Some(false) {
                        1
                    } else {
                        0
                    },
                );
            }
            Err(err) => {
                write_json_error(stdout, "adc", "invalid_json", &err.to_string())?;
                return Ok(1);
            }
        }
    }

    match adc::write_text(&output, verbose) {
        Ok(text) => {
            if !text.is_empty() {
                writeln!(stdout, "{text}")?;
            }
            Ok(0)
        }
        Err(err) => {
            writeln!(stderr, "{err}")?;
            Ok(1)
        }
    }
}

fn run_doctor<TClient>(
    client: &TClient,
    json_output: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8>
where
    TClient: BoardTransport,
{
    let mut result = DoctorResult {
        schema: JSON_SCHEMA,
        ok: false,
        command: "doctor",
        cli_version: version(),
        base_url: client.base_url().to_string(),
        probe_ok: false,
        status: None,
        status_text: None,
        error: None,
    };

    match client.send_text(BoardRequest {
        method: Method::GET,
        path: "/api/v1/status".to_string(),
        query: vec![],
        body: None,
    }) {
        Ok(output) => match parse_envelope(&output, true) {
            Ok(envelope) => {
                result.status = serde_json::from_str::<Value>(&output).ok();
                if envelope.ok == Some(false) {
                    result.error = envelope.error;
                } else {
                    result.ok = true;
                    result.probe_ok = true;
                }
            }
            Err(err) => {
                result.status_text = Some(output.trim().to_string());
                result.error = Some(error_from_envelope(err));
            }
        },
        Err(err) => {
            result.error = Some(JsonError {
                code: "status_failed".to_string(),
                message: err.to_string(),
            });
        }
    }

    finish_doctor(stdout, stderr, result, json_output)
}

fn finish_doctor(
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
    result: DoctorResult,
    json_output: bool,
) -> Result<u8> {
    let exit_code = if result.ok { 0 } else { 1 };
    if json_output {
        write_json(stdout, &result)?;
        return Ok(exit_code);
    }

    writeln!(stdout, "Radxa Linkr Debugger doctor")?;
    writeln!(stdout, "cli_version={}", result.cli_version)?;
    writeln!(stdout, "base_url={}", result.base_url)?;
    writeln!(
        stdout,
        "probe={}",
        if result.probe_ok { "ok" } else { "failed" }
    )?;
    if let Some(status) = &result.status {
        writeln!(stdout, "status={status}")?;
    }
    if let Some(status_text) = &result.status_text {
        writeln!(stdout, "status_text={status_text}")?;
    }
    if let Some(error) = &result.error {
        writeln!(stdout, "error={}: {}", error.code, error.message)?;
        if exit_code != 0 {
            writeln!(stderr, "{}: {}", error.code, error.message)?;
        }
    } else {
        writeln!(stdout, "result=ok")?;
    }
    Ok(exit_code)
}

fn has_arg(args: &[String], value: &str) -> bool {
    args.iter().any(|arg| arg == value)
}

fn is_adc_read_command(args: &[String]) -> bool {
    let cleaned = strip_passthrough_flags(args);
    cleaned.first().map(String::as_str) == Some("adc")
        && (cleaned.len() == 1 || cleaned.get(1).map(String::as_str) == Some("read"))
}

fn is_adc_record_command(args: &[String]) -> bool {
    let cleaned = strip_passthrough_flags(args);
    cleaned.first().map(String::as_str) == Some("adc")
        && cleaned.get(1).map(String::as_str) == Some("record")
}

fn is_ota_upload_command(args: &[String]) -> bool {
    let cleaned = strip_passthrough_flags(args);
    cleaned.first().map(String::as_str) == Some("ota")
        && cleaned.get(1).map(String::as_str) == Some("upload")
}

fn is_test_command(args: &[String]) -> bool {
    let cleaned = strip_passthrough_flags(args);
    cleaned.first().map(String::as_str) == Some("test")
}

fn strip_passthrough_flags(args: &[String]) -> Vec<String> {
    args.iter()
        .filter(|arg| {
            arg.as_str() != "--json" && arg.as_str() != "-v" && arg.as_str() != "--verbose"
        })
        .cloned()
        .collect()
}

fn command_name(args: &[String]) -> &str {
    args.first()
        .map(String::as_str)
        .unwrap_or("radxa-linkr-debuggerctl")
}

#[cfg(test)]
fn run_adc_record(
    target: impl Into<BoardTarget>,
    timeout: Duration,
    args: &[String],
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
    before_connect: impl FnOnce(&mut dyn Write) -> Result<()>,
) -> Result<u8> {
    let cleaned = strip_passthrough_flags(args);
    if cleaned.len() < 3 {
        writeln!(stderr, "{ADC_RECORD_USAGE}")?;
        return Ok(2);
    }

    let parsed = match parse_adc_record_args(&cleaned) {
        Ok(parsed) => parsed,
        Err(err) => {
            writeln!(stderr, "{err}")?;
            return Ok(2);
        }
    };
    run_adc_record_prepared(target, timeout, parsed, stdout, stderr, before_connect)
}

fn run_adc_record_prepared(
    target: impl Into<BoardTarget>,
    timeout: Duration,
    parsed: AdcRecordArgs,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
    before_connect: impl FnOnce(&mut dyn Write) -> Result<()>,
) -> Result<u8> {
    before_connect(stderr)?;
    crate::recorder::record_adc_ws_to_file(
        target,
        timeout,
        &parsed.output,
        parsed.max_samples,
        parsed.rate_hz,
    )?;
    writeln!(stdout, "recorded adc websocket stream to {}", parsed.output)?;
    Ok(0)
}

fn run_ota_upload<TClient>(
    client: &TClient,
    upload: BoardBinaryUpload,
    json_output: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8>
where
    TClient: BoardTransport,
{
    let size = upload.size;
    let sha256 = upload.sha256.clone();

    let output = match client.upload_binary(upload) {
        Ok(output) => output,
        Err(err) => {
            if json_output {
                write_json_error(stdout, "ota", "transport_error", &err.to_string())?;
            } else {
                writeln!(stderr, "{err}")?;
            }
            return Ok(1);
        }
    };

    match parse_envelope(&output, true) {
        Ok(envelope) => {
            if json_output {
                writeln!(stdout, "{}", output.trim())?;
            } else if envelope.ok == Some(false) {
                if let Some(error) = envelope.error {
                    writeln!(stderr, "{}: {}", error.code, error.message)?;
                } else {
                    writeln!(stderr, "ota upload failed")?;
                }
            } else {
                writeln!(stdout, "ota upload ok: {size} bytes sha256={sha256}")?;
            }
            Ok(if envelope.ok == Some(false) { 1 } else { 0 })
        }
        Err(err) => {
            if json_output {
                write_json_error(stdout, "ota", "invalid_json", &err.to_string())?;
            } else {
                writeln!(stderr, "{err}")?;
            }
            Ok(1)
        }
    }
}

fn prepare_ota_upload(path: &str) -> Result<BoardBinaryUpload, String> {
    let path_ref = Path::new(path);
    let metadata = std::fs::metadata(path_ref)
        .map_err(|err| format!("cannot access OTA image {path:?}: {err}"))?;
    if !metadata.is_file() {
        return Err(format!("OTA image {path:?} is not a regular file"));
    }
    let size = metadata.len();
    if size == 0 {
        return Err(format!("OTA image {path:?} is empty"));
    }

    let sha256 = sha256_file(path_ref)?;
    let file =
        File::open(path_ref).map_err(|err| format!("cannot open OTA image {path:?}: {err}"))?;
    Ok(BoardBinaryUpload {
        path: "/api/v1/ota/upload".to_string(),
        file,
        size,
        sha256,
    })
}

fn sha256_file(path: &Path) -> Result<String, String> {
    use sha2::{Digest, Sha256};
    use std::io::Read;

    let mut file = File::open(path)
        .map_err(|err| format!("cannot open OTA image {}: {err}", path.display()))?;
    let mut hasher = Sha256::new();
    let mut buffer = [0u8; 64 * 1024];
    loop {
        let n = file
            .read(&mut buffer)
            .map_err(|err| format!("cannot read OTA image {}: {err}", path.display()))?;
        if n == 0 {
            break;
        }
        hasher.update(&buffer[..n]);
    }
    Ok(hex_lower(&hasher.finalize()))
}

fn hex_lower(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for byte in bytes {
        out.push(HEX[(byte >> 4) as usize] as char);
        out.push(HEX[(byte & 0x0f) as usize] as char);
    }
    out
}

#[derive(Debug, PartialEq, Eq)]
struct AdcRecordArgs {
    output: String,
    max_samples: Option<usize>,
    rate_hz: i32,
}

fn parse_adc_record_args(cleaned: &[String]) -> Result<AdcRecordArgs, String> {
    if cleaned.len() < 3 {
        return Err(ADC_RECORD_USAGE.to_string());
    }

    let output = cleaned[2].clone();
    let mut positional = Vec::new();
    let mut rate_hz = crate::recorder::DEFAULT_ADC_RECORD_RATE_HZ;
    let mut index = 3usize;
    while index < cleaned.len() {
        match cleaned[index].as_str() {
            "--rate-hz" => {
                let Some(value) = cleaned.get(index + 1) else {
                    return Err(ADC_RECORD_USAGE.to_string());
                };
                rate_hz = parse_adc_record_rate_hz(value)?;
                index += 2;
            }
            other if other.starts_with("--rate-hz=") => {
                let value = other.trim_start_matches("--rate-hz=");
                rate_hz = parse_adc_record_rate_hz(value)?;
                index += 1;
            }
            other if other.starts_with('-') => {
                return Err(format!("unsupported adc record option {other:?}"));
            }
            other => {
                positional.push(other.to_string());
                index += 1;
            }
        }
    }
    if positional.len() > 1 {
        return Err(ADC_RECORD_USAGE.to_string());
    }

    let max_samples = match positional.first() {
        Some(value) => match value.parse::<usize>() {
            Ok(max_samples) if max_samples > 0 => Some(max_samples),
            _ => return Err("MAX_SAMPLES must be a positive integer".to_string()),
        },
        None => None,
    };

    Ok(AdcRecordArgs {
        output,
        max_samples,
        rate_hz,
    })
}

fn parse_adc_record_rate_hz(value: &str) -> Result<i32, String> {
    let rate_hz: i32 = value
        .parse()
        .map_err(|_| "--rate-hz must be an integer in 1..=250".to_string())?;
    if !(1..=crate::recorder::MAX_ADC_RECORD_RATE_HZ).contains(&rate_hz) {
        return Err("--rate-hz must be an integer in 1..=250".to_string());
    }
    Ok(rate_hz)
}

fn request_from_args(args: &[String]) -> Result<BoardRequest, String> {
    let cleaned = strip_passthrough_flags(args);
    if cleaned.is_empty() {
        return Err("missing command".to_string());
    }

    match cleaned[0].as_str() {
        "status" => {
            if cleaned.len() != 1 {
                return Err("usage: radxa-linkr-debuggerctl status".to_string());
            }
            Ok(get_request("/api/v1/status"))
        }
        "power" => power_request(&cleaned),
        "pd" => pd_request(&cleaned),
        "switch" => switch_request(&cleaned),
        "adc" => adc_request(&cleaned),
        "ota" => ota_request(&cleaned),
        "gpio" => gpio_request(&cleaned),
        "watchdog" => watchdog_request(&cleaned),
        "reboot" => {
            if cleaned.len() != 1 {
                return Err("usage: radxa-linkr-debuggerctl reboot".to_string());
            }
            Ok(reboot_request())
        }
        "bootloader" => {
            if cleaned.len() != 1 {
                return Err("usage: radxa-linkr-debuggerctl bootloader".to_string());
            }
            Ok(post_request("/api/v1/bootloader"))
        }
        other => Err(format!("unsupported command {:?} over HTTP", other)),
    }
}

fn pd_request(args: &[String]) -> Result<BoardRequest, String> {
    let usage = "usage: radxa-linkr-debuggerctl pd status|fixed MV|pps MV";
    match args.get(1).map(String::as_str) {
        None | Some("status") if args.len() <= 2 => Ok(get_request("/api/v1/pd")),
        Some("fixed") | Some("pps") if args.len() == 3 => {
            let voltage_mv: u16 = args[2]
                .parse()
                .map_err(|_| format!("{usage}; MV must be an integer"))?;
            let is_pps = args[1] == "pps";
            if !is_pps && ![5000, 9000, 12000, 15000, 20000].contains(&voltage_mv) {
                return Err(format!(
                    "{usage}; fixed MV must be 5000/9000/12000/15000/20000"
                ));
            }
            if is_pps && (!(3300..=20000).contains(&voltage_mv) || !voltage_mv.is_multiple_of(100))
            {
                return Err(format!(
                    "{usage}; PPS MV must be 3300..20000 in 100 mV steps"
                ));
            }
            let mode = usize::from(is_pps);
            Ok(put_request(
                "/api/v1/pd",
                json!({ "mode": mode, "voltage_mv": voltage_mv }),
            ))
        }
        _ => Err(usage.to_string()),
    }
}

fn power_request(args: &[String]) -> Result<BoardRequest, String> {
    if args.len() < 2 {
        return Err("usage: radxa-linkr-debuggerctl power list|get|set ...".to_string());
    }
    match args[1].as_str() {
        "list" => {
            if args.len() != 2 {
                return Err("usage: radxa-linkr-debuggerctl power list".to_string());
            }
            Ok(get_request("/api/v1/power"))
        }
        "get" => {
            if args.len() != 3 {
                return Err("usage: radxa-linkr-debuggerctl power get NAME".to_string());
            }
            Ok(get_request(format!("/api/v1/power/{}", args[2])))
        }
        "set" => {
            if args.len() != 4 || !matches!(args[3].as_str(), "on" | "off") {
                return Err("usage: radxa-linkr-debuggerctl power set NAME on|off".to_string());
            }
            Ok(put_request(
                format!("/api/v1/power/{}", args[2]),
                json!({ "state": args[3] }),
            ))
        }
        other => Err(format!("unsupported power action {:?}", other)),
    }
}

fn adc_request(args: &[String]) -> Result<BoardRequest, String> {
    if args.len() < 2 || args[1] != "read" {
        return Err("usage: radxa-linkr-debuggerctl adc read [NAME]".to_string());
    }
    if args.len() > 3 {
        return Err("usage: radxa-linkr-debuggerctl adc read [NAME]".to_string());
    }
    let mut query = Vec::new();
    if let Some(name) = args.get(2) {
        query.push(("channel".to_string(), name.clone()));
    }
    Ok(get_request_with_query("/api/v1/adc/read", query))
}

fn switch_request(args: &[String]) -> Result<BoardRequest, String> {
    if args.len() < 2 {
        return Err("usage: radxa-linkr-debuggerctl switch list|get|route ...".to_string());
    }
    match args[1].as_str() {
        "list" => {
            if args.len() != 2 {
                return Err("usage: radxa-linkr-debuggerctl switch list".to_string());
            }
            Ok(get_request("/api/v1/switch"))
        }
        "get" => {
            if args.len() != 3 {
                return Err("usage: radxa-linkr-debuggerctl switch get NAME".to_string());
            }
            Ok(get_request(format!("/api/v1/switch/{}", args[2])))
        }
        "route" => {
            if args.len() != 4 {
                return Err("usage: radxa-linkr-debuggerctl switch route NAME ROUTE".to_string());
            }
            Ok(put_request(
                format!("/api/v1/switch/{}", args[2]),
                json!({ "route": args[3] }),
            ))
        }
        other => Err(format!("unsupported switch action {:?}", other)),
    }
}

fn gpio_request(args: &[String]) -> Result<BoardRequest, String> {
    if args.len() < 2 {
        return Err("usage: radxa-linkr-debuggerctl gpio list|set|input ...".to_string());
    }
    match args[1].as_str() {
        "list" => {
            if args.len() != 2 {
                return Err("usage: radxa-linkr-debuggerctl gpio list".to_string());
            }
            Ok(get_request("/api/v1/gpio"))
        }
        "input" => {
            if args.len() != 3 {
                return Err("usage: radxa-linkr-debuggerctl gpio input NAME".to_string());
            }
            Ok(put_request(
                format!("/api/v1/gpio/{}", args[2]),
                json!({ "direction": "input" }),
            ))
        }
        "set" => {
            if args.len() != 4 {
                return Err("usage: radxa-linkr-debuggerctl gpio set NAME 0|1".to_string());
            }
            let value = match args[3].as_str() {
                "0" => 0,
                "1" => 1,
                _ => return Err("usage: radxa-linkr-debuggerctl gpio set NAME 0|1".to_string()),
            };
            Ok(put_request(
                format!("/api/v1/gpio/{}", args[2]),
                json!({ "direction": "output", "value": value }),
            ))
        }
        other => Err(format!("unsupported gpio action {:?}", other)),
    }
}

fn watchdog_request(args: &[String]) -> Result<BoardRequest, String> {
    if args.len() != 2 {
        return Err("usage: radxa-linkr-debuggerctl watchdog status".to_string());
    }
    match args[1].as_str() {
        "status" => Ok(get_request("/api/v1/watchdog")),
        other => Err(format!(
            "unsupported watchdog action {:?} (watchdog is supervised by firmware)",
            other
        )),
    }
}

fn ota_request(args: &[String]) -> Result<BoardRequest, String> {
    if args.len() < 2 {
        return Err(
            "usage: radxa-linkr-debuggerctl ota status|upload|test|confirm ...".to_string(),
        );
    }
    match args[1].as_str() {
        "status" => {
            if args.len() != 2 {
                return Err("usage: radxa-linkr-debuggerctl ota status".to_string());
            }
            Ok(get_request("/api/v1/ota"))
        }
        "upload" => Err("usage: radxa-linkr-debuggerctl ota upload PATH".to_string()),
        "test" => {
            if args.len() != 2 {
                return Err("usage: radxa-linkr-debuggerctl ota test".to_string());
            }
            Ok(post_request("/api/v1/ota/test"))
        }
        "confirm" => {
            if args.len() != 2 {
                return Err("usage: radxa-linkr-debuggerctl ota confirm".to_string());
            }
            Ok(post_request("/api/v1/ota/confirm"))
        }
        other => Err(format!("unsupported ota action {:?}", other)),
    }
}

fn get_request(path: impl Into<String>) -> BoardRequest {
    BoardRequest {
        method: Method::GET,
        path: path.into(),
        query: vec![],
        body: None,
    }
}

fn get_request_with_query(path: impl Into<String>, query: Vec<(String, String)>) -> BoardRequest {
    BoardRequest {
        method: Method::GET,
        path: path.into(),
        query,
        body: None,
    }
}

fn put_request(path: impl Into<String>, body: Value) -> BoardRequest {
    BoardRequest {
        method: Method::PUT,
        path: path.into(),
        query: vec![],
        body: Some(body),
    }
}

fn post_request(path: impl Into<String>) -> BoardRequest {
    BoardRequest {
        method: Method::POST,
        path: path.into(),
        query: vec![],
        body: None,
    }
}

fn looks_like_json(output: &str) -> bool {
    let trimmed = output.trim();
    trimmed.starts_with('{') || trimmed.starts_with('[')
}

fn missing_command(
    json_output: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8> {
    if json_output {
        write_json_error(
            stdout,
            "radxa-linkr-debuggerctl",
            "missing_command",
            "missing command, for example: adc read",
        )?;
    } else {
        writeln!(stderr, "missing command, for example: adc read")?;
        write_usage(stderr)?;
    }
    Ok(2)
}

fn unsupported_raw(
    json_output: bool,
    stdout: &mut dyn Write,
    stderr: &mut dyn Write,
) -> Result<u8> {
    if json_output {
        write_json_error(
            stdout,
            "raw",
            "unsupported_raw",
            "raw shell commands are not available over HTTP",
        )?;
    } else {
        writeln!(stderr, "raw shell commands are not available over HTTP")?;
    }
    Ok(2)
}

fn error_from_envelope(err: EnvelopeError) -> JsonError {
    JsonError {
        code: "invalid_json".to_string(),
        message: err.to_string(),
    }
}

pub fn write_json_error(
    writer: &mut dyn Write,
    command: &str,
    code: &str,
    message: &str,
) -> Result<()> {
    let json = render_failure(command, code, message);
    writeln!(writer, "{json}")?;
    Ok(())
}

fn write_json<T: Serialize>(writer: &mut dyn Write, value: &T) -> Result<()> {
    serde_json::to_writer(&mut *writer, value)?;
    writeln!(writer)?;
    Ok(())
}

fn write_usage(writer: &mut dyn Write) -> Result<()> {
    writeln!(writer, "usage: radxa-linkr-debuggerctl [--url URL] [--timeout 2s] [--json] [-v] [-d] [--version] <command> [args...]\n")?;
    writeln!(writer, "examples:")?;
    writeln!(writer, "  radxa-linkr-debuggerctl status")?;
    writeln!(writer, "  radxa-linkr-debuggerctl --json status")?;
    writeln!(writer, "  radxa-linkr-debuggerctl doctor")?;
    writeln!(writer, "  radxa-linkr-debuggerctl discover --json")?;
    writeln!(
        writer,
        "  # Target: --url/--addr/--port > LINKR_BOARD_URL > verified local /30 discovery"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl power set 12v_out on")?;
    writeln!(writer, "  radxa-linkr-debuggerctl pd fixed 5000")?;
    writeln!(writer, "  radxa-linkr-debuggerctl pd pps 9000")?;
    writeln!(writer, "  radxa-linkr-debuggerctl adc read")?;
    writeln!(writer, "  radxa-linkr-debuggerctl adc read -v 5v_out")?;
    writeln!(writer, "  radxa-linkr-debuggerctl config show")?;
    writeln!(
        writer,
        "  radxa-linkr-debuggerctl config save power/12v_out"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl config clear")?;
    writeln!(
        writer,
        "  radxa-linkr-debuggerctl ip show  # net is an alias"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl ip mac 02:11:22:33:44:55")?;
    writeln!(writer, "  radxa-linkr-debuggerctl ip network 10.0.0.0/30")?;
    writeln!(
        writer,
        "  radxa-linkr-debuggerctl adc record /tmp/adc.ndjson 1000 --rate-hz 250"
    )?;
    writeln!(
        writer,
        "  adc record --rate-hz HZ: 1..=250 Hz (default: 250 Hz)"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl ota status")?;
    writeln!(
        writer,
        "  radxa-linkr-debuggerctl ota upload /tmp/firmware.bin"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl test run script.ndjson")?;
    writeln!(
        writer,
        "  radxa-linkr-debuggerctl task run builtin/maskrom/5v_out --confirm"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl watchdog status\n")?;
    writeln!(writer, "  radxa-linkr-debuggerctl reboot")?;
    writeln!(
        writer,
        "      Normal cold restart; does not enter ROM BOOTSEL"
    )?;
    writeln!(writer, "  radxa-linkr-debuggerctl bootloader")?;
    writeln!(
        writer,
        "      Enter ROM BOOTSEL; separate from normal reboot\n"
    )?;
    writeln!(writer, "      --url <URL>")?;
    writeln!(writer, "      --addr <ADDR>")?;
    writeln!(writer, "      --port <PORT>")?;
    writeln!(writer, "      --timeout <TIMEOUT>")?;
    writeln!(writer, "      --raw")?;
    writeln!(writer, "      --json")?;
    writeln!(writer, "  -v, --verbose")?;
    writeln!(writer, "  -d, --desktop")?;
    writeln!(writer, "      --version")?;
    writeln!(writer, "  -h, --help")?;
    Ok(())
}

#[cfg(test)]
#[path = "app_discovery_tests.rs"]
mod discovery_tests;

#[cfg(test)]
mod tests {
    use super::*;
    use crate::client_url::DEFAULT_BASE_URL;
    use clap::Parser;
    use serde_json::Value;
    use std::cell::RefCell;
    use std::io::Read;

    #[derive(Default)]
    struct FakeClient {
        requests: RefCell<Vec<BoardRequest>>,
        uploads: RefCell<Vec<FakeUpload>>,
        response: String,
        upload_response: String,
        err: Option<String>,
        upload_err: Option<String>,
        reboot_accepted_without_body: bool,
        base_url: String,
    }

    #[derive(Debug, PartialEq, Eq)]
    struct FakeUpload {
        path: String,
        size: u64,
        sha256: String,
        body: Vec<u8>,
    }

    impl BoardTransport for FakeClient {
        fn send_text(&self, request: BoardRequest) -> Result<String> {
            self.requests.borrow_mut().push(request);
            if let Some(err) = &self.err {
                return Err(anyhow::anyhow!(err.clone()));
            }
            Ok(self.response.clone())
        }

        fn upload_binary(&self, mut request: BoardBinaryUpload) -> Result<String> {
            let mut body = Vec::new();
            request.file.read_to_end(&mut body)?;
            self.uploads.borrow_mut().push(FakeUpload {
                path: request.path,
                size: request.size,
                sha256: request.sha256,
                body,
            });
            if let Some(err) = &self.upload_err {
                return Err(anyhow::anyhow!(err.clone()));
            }
            Ok(self.upload_response.clone())
        }

        fn base_url(&self) -> &str {
            if self.base_url.is_empty() {
                DEFAULT_BASE_URL
            } else {
                &self.base_url
            }
        }

        fn send_reboot(&self) -> Result<Option<String>> {
            self.requests.borrow_mut().push(reboot_request());
            if let Some(err) = &self.err {
                return Err(anyhow::anyhow!(err.clone()));
            }
            if self.reboot_accepted_without_body {
                Ok(None)
            } else {
                Ok(Some(self.response.clone()))
            }
        }
    }

    struct FakeTuiRunner {
        called: RefCell<bool>,
        seen_base_url: RefCell<String>,
        seen_timeout: RefCell<Duration>,
        code: u8,
    }

    impl FakeTuiRunner {
        fn new(code: u8) -> Self {
            Self {
                called: RefCell::new(false),
                seen_base_url: RefCell::new(String::new()),
                seen_timeout: RefCell::new(Duration::ZERO),
                code,
            }
        }
    }

    impl TuiRunner for FakeTuiRunner {
        fn run_tui(
            &self,
            target: &BoardTarget,
            timeout: Duration,
            _stdout: &mut dyn Write,
            _stderr: &mut dyn Write,
        ) -> Result<u8> {
            *self.called.borrow_mut() = true;
            *self.seen_base_url.borrow_mut() = target.base_url.clone();
            *self.seen_timeout.borrow_mut() = timeout;
            Ok(self.code)
        }
    }

    #[test]
    fn prefers_url_flag() {
        let cli = Cli::parse_from(["cmd", "--url", "http://example.com", "status"]);
        assert_eq!(
            discovery::configured_url(&cli, None),
            Some("http://example.com")
        );
    }

    #[test]
    fn detects_json_output() {
        assert!(looks_like_json("{\"ok\":true}"));
    }

    #[test]
    fn run_without_args_starts_tui() {
        let cli = Cli::parse_from(["cmd"]);
        let client = FakeClient::default();
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        assert!(*tui.called.borrow());
        assert_eq!(&*tui.seen_base_url.borrow(), DEFAULT_BASE_URL);
        assert_eq!(*tui.seen_timeout.borrow(), Duration::from_secs(2));
    }

    #[test]
    fn run_status_uses_http_client() {
        let cli = Cli::parse_from(["cmd", "status"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"status","project":"radxa-linkr-debugger"}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].method, Method::GET);
        assert_eq!(requests[0].path, "/api/v1/status");
    }

    #[test]
    fn pd_fixed_and_pps_requests_use_pd_endpoint() {
        let fixed = request_from_args(&["pd".into(), "fixed".into(), "5000".into()]).unwrap();
        assert_eq!(fixed.method, Method::PUT);
        assert_eq!(fixed.path, "/api/v1/pd");
        assert_eq!(fixed.body, Some(json!({"mode": 0, "voltage_mv": 5000})));

        let pps = request_from_args(&["pd".into(), "pps".into(), "9000".into()]).unwrap();
        assert_eq!(pps.method, Method::PUT);
        assert_eq!(pps.path, "/api/v1/pd");
        assert_eq!(pps.body, Some(json!({"mode": 1, "voltage_mv": 9000})));

        assert!(request_from_args(&["pd".into(), "fixed".into(), "28000".into()]).is_err());
        assert!(request_from_args(&["pd".into(), "pps".into(), "20050".into()]).is_err());
    }

    #[test]
    fn run_raw_command_is_rejected_over_http() {
        let cli = Cli::parse_from(["cmd", "--raw", "status"]);
        let client = FakeClient::default();
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 2);
        assert!(String::from_utf8(stderr)
            .unwrap()
            .contains("raw shell commands are not available"));
    }

    #[test]
    fn run_adc_read_default_text_uses_raw_current() {
        let cli = Cli::parse_from(["cmd", "adc", "read", "5v_out"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"adc","action":"read","readings":[{"name":"5v_out","signal":"S_C_5V","power_enabled":true,"sensor_channel":"current","unit":"A","sensor_value":{"val1":0,"val2":850000},"current_ua":850000}]}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].path, "/api/v1/adc/read");
        assert_eq!(
            requests[0].query[0],
            ("channel".to_string(), "5v_out".to_string())
        );
        assert_eq!(
            String::from_utf8(stdout).unwrap().trim(),
            "5v_out=0.850000A"
        );
    }

    #[test]
    fn run_adc_read_json_preserves_raw_current_fields() {
        let cli = Cli::parse_from(["cmd", "--json", "adc", "read", "5v_out"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"adc","action":"read","readings":[{"name":"5v_out","signal":"S_C_5V","power_enabled":true,"sensor_channel":"current","unit":"A","sensor_value":{"val1":0,"val2":850000},"current_ua":850000}]}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        assert_eq!(
            String::from_utf8(stdout).unwrap().trim(),
            r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"adc","action":"read","readings":[{"name":"5v_out","signal":"S_C_5V","raw":null,"power_enabled":true,"sensor_channel":"current","unit":"A","sensor_value":{"val1":0,"val2":850000},"current_ua":850000}]}"#
        );
    }

    #[test]
    fn run_adc_read_verbose_flag_after_command_is_honored() {
        let cli = Cli::parse_from(["cmd", "adc", "read", "-v", "5v_out"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"adc","action":"read","readings":[{"name":"5v_out","signal":"S_C_5V","power_enabled":true,"sensor_channel":"current","unit":"A","sensor_value":{"val1":0,"val2":850000},"current_ua":850000}]}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        assert_eq!(
            String::from_utf8(stdout).unwrap().trim(),
            "5v_out signal=S_C_5V power=on current=0.850000A current_ua=850000 raw=null"
        );
    }

    #[test]
    fn run_adc_read_power_disabled_still_reports_raw_current() {
        let cli = Cli::parse_from(["cmd", "adc", "read", "5v_out"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"adc","action":"read","readings":[{"name":"5v_out","signal":"S_C_5V","power_enabled":false,"raw":24,"mv":19,"sensor_channel":"current","unit":"A","sensor_value":{"val1":0,"val2":850000},"current_ua":850000}]}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        assert_eq!(
            String::from_utf8(stdout).unwrap().trim(),
            "5v_out=0.850000A voltage=0.019000V"
        );
    }

    #[test]
    fn run_adc_read_voltage_renders_volts() {
        let cli = Cli::parse_from(["cmd", "adc", "read", "adc3"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"adc","action":"read","readings":[{"name":"adc3","signal":"ADC3","raw":42,"mv":1234,"sensor_channel":"voltage","unit":"V","sensor_value":{"val1":1,"val2":234000}}]}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();

        assert_eq!(code, 0);
        assert_eq!(String::from_utf8(stdout).unwrap().trim(), "adc3=1.234000V");
    }

    #[test]
    fn parse_adc_record_rate_accepts_firmware_supported_range() {
        assert_eq!(parse_adc_record_rate_hz("1").unwrap(), 1);
        assert_eq!(parse_adc_record_rate_hz("250").unwrap(), 250);
        for invalid in ["-1", "0", "251", "1000", "2147483648", "1.5", "fast", ""] {
            assert_eq!(
                parse_adc_record_rate_hz(invalid).unwrap_err(),
                "--rate-hz must be an integer in 1..=250"
            );
        }
    }

    #[test]
    fn parse_adc_record_args_accepts_optional_rate() {
        let parsed = parse_adc_record_args(&[
            "adc".to_string(),
            "record".to_string(),
            "/tmp/adc.ndjson".to_string(),
            "42".to_string(),
            "--rate-hz".to_string(),
            "125".to_string(),
        ])
        .unwrap();

        assert_eq!(parsed.output, "/tmp/adc.ndjson");
        assert_eq!(parsed.max_samples, Some(42));
        assert_eq!(parsed.rate_hz, 125);
    }

    #[test]
    fn parse_adc_record_args_keeps_default_rate() {
        let parsed = parse_adc_record_args(&[
            "adc".to_string(),
            "record".to_string(),
            "/tmp/adc.ndjson".to_string(),
        ])
        .unwrap();

        assert_eq!(parsed.max_samples, None);
        assert_eq!(parsed.rate_hz, 250);
    }

    #[test]
    fn parse_adc_record_args_accepts_equals_rate_option() {
        let args = ["adc", "record", "/tmp/adc.ndjson", "--rate-hz=250"].map(str::to_string);
        assert_eq!(parse_adc_record_args(&args).unwrap().rate_hz, 250);
    }

    #[test]
    fn adc_record_rejects_out_of_range_rate_options_before_connecting() {
        for options in [vec!["--rate-hz", "251"], vec!["--rate-hz=251"]] {
            let args: Vec<_> = ["adc", "record", "/tmp/adc.ndjson"]
                .into_iter()
                .chain(options)
                .map(str::to_string)
                .collect();
            let mut stdout = Vec::new();
            let mut stderr = Vec::new();
            let code = run_adc_record(
                "not-a-url",
                Duration::ZERO,
                &args,
                &mut stdout,
                &mut stderr,
                |_| Ok(()),
            )
            .unwrap();
            assert_eq!(code, 2);
            assert!(stdout.is_empty());
            assert_eq!(
                String::from_utf8(stderr).unwrap().trim(),
                "--rate-hz must be an integer in 1..=250"
            );
        }
    }

    #[test]
    fn run_power_set_maps_to_power_endpoint() {
        let cli = Cli::parse_from(["cmd", "power", "set", "12v_out", "off"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"power","action":"set","power_output":{"name":"12v_out","state":"off"}}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].method, Method::PUT);
        assert_eq!(requests[0].path, "/api/v1/power/12v_out");
        assert_eq!(requests[0].body.as_ref().unwrap()["state"], "off");
    }

    #[test]
    fn power_vdd_5v_is_exposed_like_other_outputs() {
        let cli = Cli::parse_from(["cmd", "power", "set", "vdd_5v", "off"]);
        let client = FakeClient::default();
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].method, Method::PUT);
        assert_eq!(requests[0].path, "/api/v1/power/vdd_5v");
        assert_eq!(requests[0].body.as_ref().unwrap()["state"], "off");
    }

    #[test]
    fn run_switch_rejects_invalid_arity_before_any_io() {
        for args in [
            vec!["cmd", "switch", "route", "aux"],
            vec!["cmd", "switch", "route", "aux", "right", "extra"],
        ] {
            let cli = Cli::parse_from(args);
            let client = FakeClient::default();
            let tui = FakeTuiRunner::new(0);
            let mut stdout = Vec::new();
            let mut stderr = Vec::new();

            let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
            assert_eq!(code, 2);
            assert!(client.requests.borrow().is_empty());
        }
    }

    #[test]
    fn run_switch_sends_only_the_generic_switch_request() {
        let cli = Cli::parse_from(["cmd", "switch", "route", "aux", "right"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"switch","action":"route","name":"aux","route":"right"}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].method, Method::PUT);
        assert_eq!(requests[0].path, "/api/v1/switch/aux");
        assert_eq!(requests[0].body.as_ref().unwrap()["route"], "right");
    }

    #[test]
    fn removed_x1_2_usb_switch_surfaces_firmware_rejection_without_power_requests() {
        let cli = Cli::parse_from(["cmd", "--json", "switch", "route", "usb", "pc"]);
        let body = r#"{"schema":"radxa-linkr-debugger.v1","ok":false,"command":"switch","error":{"code":"unknown_switch","message":"unknown switch"}}"#;
        let client = FakeClient {
            response: body.to_string(),
            ..Default::default()
        };
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();
        assert_eq!(
            execute_with_io(
                cli,
                &client,
                &FakeTuiRunner::new(0),
                &mut stdout,
                &mut stderr
            )
            .unwrap(),
            1
        );
        assert_eq!(String::from_utf8(stdout).unwrap().trim(), body);
        assert!(stderr.is_empty());
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].path, "/api/v1/switch/usb");
    }

    #[test]
    fn run_reboot_posts_once_to_the_normal_reboot_endpoint() {
        let cli = Cli::parse_from(["cmd", "reboot"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"reboot","accepted":true}"#
                .to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();

        assert_eq!(code, 0);
        assert!(stderr.is_empty());
        let requests = client.requests.borrow();
        assert_eq!(requests.len(), 1);
        assert_eq!(requests[0].method, Method::POST);
        assert_eq!(requests[0].path, "/api/v1/reboot");
        assert_eq!(requests[0].body, None);
    }

    #[test]
    fn reboot_strictly_rejects_every_extra_argument_without_board_access() {
        for args in [
            vec!["cmd", "reboot", "now"],
            vec!["cmd", "reboot", "--json"],
            vec!["cmd", "--json", "reboot", "extra"],
        ] {
            let cli = Cli::parse_from(args.clone());
            let client = FakeClient::default();
            let tui = FakeTuiRunner::new(0);
            let mut stdout = Vec::new();
            let mut stderr = Vec::new();

            let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();

            assert_eq!(code, 2, "args={args:?}");
            assert!(client.requests.borrow().is_empty(), "args={args:?}");
            assert!(
                String::from_utf8_lossy(&stdout).contains("radxa-linkr-debuggerctl reboot")
                    || String::from_utf8_lossy(&stderr)
                        .contains("usage: radxa-linkr-debuggerctl reboot"),
                "args={args:?} stdout={} stderr={}",
                String::from_utf8_lossy(&stdout),
                String::from_utf8_lossy(&stderr)
            );
        }
    }

    #[test]
    fn json_reboot_treats_accepted_response_without_body_as_success() {
        let cli = Cli::parse_from(["cmd", "--json", "reboot"]);
        let client = FakeClient {
            reboot_accepted_without_body: true,
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();

        assert_eq!(code, 0);
        assert!(stderr.is_empty());
        assert_eq!(client.requests.borrow().len(), 1);
        let output: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(output["command"], "reboot");
        assert_eq!(output["accepted"], true);
        assert_eq!(output["mode"], "normal");
        assert_eq!(output["rom_bootsel"], false);
    }

    #[test]
    fn reboot_and_bootloader_remain_distinct_post_endpoints() {
        let reboot = request_from_args(&["reboot".to_string()]).unwrap();
        let bootloader = request_from_args(&["bootloader".to_string()]).unwrap();

        assert_eq!(reboot.method, Method::POST);
        assert_eq!(reboot.path, "/api/v1/reboot");
        assert_eq!(bootloader.method, Method::POST);
        assert_eq!(bootloader.path, "/api/v1/bootloader");
        assert_ne!(reboot.path, bootloader.path);
    }

    #[test]
    fn recovery_enter_is_not_a_top_level_control_command() {
        // Given: the removed dedicated recovery command with confirmation.
        let cli = Cli::parse_from([
            "cmd",
            "recovery",
            "enter",
            "rockchip-maskrom",
            "12v_out",
            "--confirm",
        ]);
        let client = FakeClient::default();
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        // When: the CLI dispatcher receives it.
        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();

        // Then: it is rejected without sending a control request.
        assert_eq!(code, 2);
        assert!(client.requests.borrow().is_empty());
    }

    #[test]
    fn gpio_set_rejects_invalid_values_without_requests() {
        for value in ["typo", "", "2", "-1", "2147483648", "01", "+1", " 1", "1.0"] {
            for json in [false, true] {
                let mut args = vec!["cmd", "gpio", "set", "GP13", value];
                if json {
                    args.insert(1, "--json");
                }
                let cli = Cli::parse_from(args);
                let client = FakeClient::default();
                let mut stdout = Vec::new();
                let mut stderr = Vec::new();
                let code = execute_with_io(
                    cli,
                    &client,
                    &FakeTuiRunner::new(0),
                    &mut stdout,
                    &mut stderr,
                )
                .unwrap();
                assert_eq!(code, 2, "value={value:?}, json={json}");
                assert!(client.requests.borrow().is_empty());
                if json {
                    let response: Value = serde_json::from_slice(&stdout).unwrap();
                    assert_eq!(response["error"]["code"], "usage");
                } else {
                    assert!(String::from_utf8(stderr).unwrap().contains("0|1"));
                }
            }
        }
        for (value, expected) in [("0", 0), ("1", 1)] {
            let request = gpio_request(&["gpio", "set", "GP13", value].map(str::to_owned)).unwrap();
            assert_eq!(request.body.unwrap()["value"], expected);
        }
    }

    #[test]
    fn run_sd_gpio_and_bootloader_mappings() {
        let tests = [
            (
                vec!["cmd", "gpio", "input", "GP13"],
                Method::PUT,
                "/api/v1/gpio/GP13",
            ),
            (
                vec!["cmd", "gpio", "set", "GP13", "1"],
                Method::PUT,
                "/api/v1/gpio/GP13",
            ),
            (
                vec!["cmd", "gpio", "set", "CON_MAS", "1"],
                Method::PUT,
                "/api/v1/gpio/CON_MAS",
            ),
            (
                vec!["cmd", "watchdog", "status"],
                Method::GET,
                "/api/v1/watchdog",
            ),
            (
                vec!["cmd", "bootloader"],
                Method::POST,
                "/api/v1/bootloader",
            ),
        ];

        for (args, method, path) in tests {
            let cli = Cli::parse_from(args.clone());
            let client = FakeClient {
                response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"ok"}"#
                    .to_string(),
                ..Default::default()
            };
            let tui = FakeTuiRunner::new(0);
            let mut stdout = Vec::new();
            let mut stderr = Vec::new();

            let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
            assert_eq!(code, 0, "args={args:?}");
            let requests = client.requests.borrow();
            assert_eq!(requests.len(), 1, "args={args:?}");
            assert_eq!(requests[0].method, method, "args={args:?}");
            assert_eq!(requests[0].path, path, "args={args:?}");
        }
    }

    #[test]
    fn run_ota_standard_commands_map_to_frozen_endpoints() {
        let tests = [
            (vec!["cmd", "ota", "status"], Method::GET, "/api/v1/ota"),
            (vec!["cmd", "ota", "test"], Method::POST, "/api/v1/ota/test"),
            (
                vec!["cmd", "ota", "confirm"],
                Method::POST,
                "/api/v1/ota/confirm",
            ),
        ];

        for (args, method, path) in tests {
            let cli = Cli::parse_from(args.clone());
            let client = FakeClient {
                response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"ota"}"#
                    .to_string(),
                ..Default::default()
            };
            let tui = FakeTuiRunner::new(0);
            let mut stdout = Vec::new();
            let mut stderr = Vec::new();

            let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
            assert_eq!(code, 0, "args={args:?}");
            let requests = client.requests.borrow();
            assert_eq!(requests.len(), 1, "args={args:?}");
            assert_eq!(requests[0].method, method, "args={args:?}");
            assert_eq!(requests[0].path, path, "args={args:?}");
            assert!(client.uploads.borrow().is_empty(), "args={args:?}");
        }
    }

    #[test]
    fn run_ota_upload_streams_file_with_size_and_sha256() {
        let path = temp_file_path("ota-upload");
        std::fs::write(&path, b"abc123").unwrap();
        let cli = Cli::parse_from(["cmd", "ota", "upload", path.to_str().unwrap()]);
        let client = FakeClient {
            upload_response:
                r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"ota","action":"upload"}"#
                    .to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        let _ = std::fs::remove_file(&path);

        assert_eq!(code, 0);
        assert!(client.requests.borrow().is_empty());
        let uploads = client.uploads.borrow();
        assert_eq!(uploads.len(), 1);
        assert_eq!(uploads[0].path, "/api/v1/ota/upload");
        assert_eq!(uploads[0].size, 6);
        assert_eq!(uploads[0].body, b"abc123");
        assert_eq!(
            uploads[0].sha256,
            "6ca13d52ca70c883e0f0bb101e425a89e8624de51db2d2392593af6a84118090"
        );
        assert_eq!(
            String::from_utf8(stdout).unwrap().trim(),
            "ota upload ok: 6 bytes sha256=6ca13d52ca70c883e0f0bb101e425a89e8624de51db2d2392593af6a84118090"
        );
    }

    #[test]
    fn run_json_ota_upload_returns_board_response() {
        let path = temp_file_path("ota-upload-json");
        std::fs::write(&path, b"abc123").unwrap();
        let cli = Cli::parse_from(["cmd", "--json", "ota", "upload", path.to_str().unwrap()]);
        let response =
            r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"ota","action":"upload"}"#;
        let client = FakeClient {
            upload_response: response.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        let _ = std::fs::remove_file(&path);

        assert_eq!(code, 0);
        assert_eq!(String::from_utf8(stdout).unwrap().trim(), response);
    }

    #[test]
    fn run_json_ota_upload_preserves_board_error_envelope() {
        let path = temp_file_path("ota-json-board-error");
        std::fs::write(&path, b"abc123").unwrap();
        let cli = Cli::parse_from(["cmd", "--json", "ota", "upload", path.to_str().unwrap()]);
        let response = r#"{"schema":"radxa-linkr-debugger.v1","ok":false,"command":"ota","error":{"code":"image_too_large","message":"OTA upload failed validation"}}"#;
        let client = FakeClient {
            upload_response: response.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        let _ = std::fs::remove_file(&path);

        assert_eq!(code, 1);
        assert_eq!(String::from_utf8(stdout).unwrap().trim(), response);
        assert!(stderr.is_empty());
    }

    #[test]
    fn run_ota_upload_rejects_missing_and_empty_files_before_board_access() {
        let missing = temp_file_path("ota-missing");
        let empty = temp_file_path("ota-empty");
        std::fs::write(&empty, b"").unwrap();

        for path in [&missing, &empty] {
            let cli = Cli::parse_from(["cmd", "ota", "upload", path.to_str().unwrap()]);
            let client = FakeClient::default();
            let tui = FakeTuiRunner::new(0);
            let mut stdout = Vec::new();
            let mut stderr = Vec::new();

            let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
            assert_eq!(code, 2);
            assert!(client.requests.borrow().is_empty());
            assert!(client.uploads.borrow().is_empty());
            assert!(!String::from_utf8(stderr).unwrap().trim().is_empty());
        }
        let _ = std::fs::remove_file(&empty);
    }

    #[test]
    fn run_json_ota_upload_reports_structured_local_and_transport_errors() {
        let missing = temp_file_path("ota-json-missing");
        let cli = Cli::parse_from(["cmd", "--json", "ota", "upload", missing.to_str().unwrap()]);
        let client = FakeClient::default();
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 2);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["command"], "ota");
        assert_eq!(got["error"]["code"], "invalid_file");

        let path = temp_file_path("ota-json-transport");
        std::fs::write(&path, b"abc123").unwrap();
        let cli = Cli::parse_from(["cmd", "--json", "ota", "upload", path.to_str().unwrap()]);
        let client = FakeClient {
            upload_err: Some("upload failed".to_string()),
            ..Default::default()
        };
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        let _ = std::fs::remove_file(&path);
        assert_eq!(code, 1);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["command"], "ota");
        assert_eq!(got["error"]["code"], "transport_error");
        assert!(stderr.is_empty());
    }

    #[test]
    fn run_watchdog_feed_is_rejected_locally() {
        let cli = Cli::parse_from(["cmd", "watchdog", "feed"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"ok"}"#
                .to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 2);
        assert_eq!(client.requests.borrow().len(), 0);
        assert!(String::from_utf8(stderr)
            .unwrap()
            .contains("unsupported watchdog action"));
    }

    #[test]
    fn run_json_watchdog_feed_is_rejected_locally() {
        let cli = Cli::parse_from(["cmd", "--json", "watchdog", "feed"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"ok"}"#
                .to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 2);
        assert_eq!(client.requests.borrow().len(), 0);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["ok"], false);
        assert_eq!(got["command"], "watchdog");
        assert_eq!(got["error"]["code"], "usage");
    }

    #[test]
    fn doctor_with_extra_args_returns_usage() {
        let cli = Cli::parse_from(["cmd", "doctor", "extra"]);
        let client = FakeClient::default();
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 2);
        assert!(String::from_utf8(stderr)
            .unwrap()
            .contains("usage: radxa-linkr-debuggerctl doctor"));
    }

    #[test]
    fn run_json_command_returns_failure_on_board_error() {
        let cli = Cli::parse_from(["cmd", "--json", "power", "get", "missing"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":false,"command":"power","error":{"code":"unknown_power_output","message":"unknown power output"}}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 1);
        assert_eq!(String::from_utf8(stdout).unwrap().trim(), client.response);
    }

    #[test]
    fn run_json_rejects_old_text_firmware_output() {
        let cli = Cli::parse_from(["cmd", "--json", "status"]);
        let client = FakeClient {
            response: "project=radxa-linkr-debugger".to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 1);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["ok"], false);
        assert_eq!(got["command"], "status");
        assert_eq!(got["error"]["code"], "invalid_json");
    }

    #[test]
    fn run_reports_transport_error() {
        let cli = Cli::parse_from(["cmd", "status"]);
        let client = FakeClient {
            err: Some("dial failed".to_string()),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 1);
        assert!(String::from_utf8(stderr).unwrap().contains("dial failed"));
    }

    #[test]
    fn run_help_returns_success() {
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = run_with_io(["cmd", "--help"], &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let stdout = String::from_utf8(stdout).unwrap();
        let stderr = String::from_utf8(stderr).unwrap();
        assert!(stdout.is_empty());
        assert!(stderr.contains("ip network 10.0.0.0/30"));
        assert!(stderr.contains("adc record --rate-hz HZ: 1..=250 Hz (default: 250 Hz)"));
        assert!(stderr.contains("Normal cold restart; does not enter ROM BOOTSEL"));
        assert!(stderr.contains("Enter ROM BOOTSEL; separate from normal reboot"));
    }

    #[test]
    fn run_version_returns_success_without_board_access() {
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = run_with_io(["cmd", "--version"], &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        assert_eq!(
            String::from_utf8(stdout).unwrap().trim(),
            format!("radxa-linkr-debuggerctl {}", version())
        );
    }

    #[test]
    fn version_matches_the_cargo_package_version() {
        assert_eq!(version(), env!("CARGO_PKG_VERSION"));
        assert_ne!(version(), "dev");
    }

    #[test]
    fn run_json_version_returns_success_without_board_access() {
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = run_with_io(["cmd", "--json", "--version"], &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["schema"], JSON_SCHEMA);
        assert_eq!(got["command"], "version");
        assert_eq!(got["version"], version());
    }

    #[test]
    fn doctor_json_reports_http_status() {
        let cli = Cli::parse_from(["cmd", "--json", "--url", "http://172.29.203.1", "doctor"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"status","project":"radxa-linkr-debugger"}"#.to_string(),
            base_url: "http://172.29.203.1".to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["ok"], true);
        assert_eq!(got["base_url"], "http://172.29.203.1");
        assert_eq!(got["probe_ok"], true);
    }

    #[test]
    fn doctor_json_reports_http_failure() {
        let cli = Cli::parse_from(["cmd", "--json", "doctor"]);
        let client = FakeClient {
            err: Some("connection refused".to_string()),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 1);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["ok"], false);
        assert_eq!(got["error"]["code"], "status_failed");
    }

    #[test]
    fn status_json_includes_board_monitoring_shape() {
        let cli = Cli::parse_from(["cmd", "--json", "status"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"status","project":"radxa-linkr-debugger","board_monitoring":{"temperature":{"available":false,"reason":"no_zephyr_temperature_device"},"heap":{"available":true,"reason":"","source":"system_heap","free_bytes":6144,"allocated_bytes":2048,"max_allocated_bytes":3072,"total_bytes":8192},"memory":{"available":true,"reason":"","source":"zephyr","coverage":"heap_and_stacks","pressure_pct_x100":4250,"limiting_component":"thread_stack","limiting_name":"main","system_heap_pressure_pct_x100":3000,"current_pressure":{"available":true,"reason":"","coverage":"heap_and_stacks","pressure_pct_x100":3000,"limiting_component":"system_heap","limiting_name":"","tie_count":1},"peak_pressure":{"available":true,"reason":"","coverage":"heap_and_stacks","pressure_pct_x100":4250,"limiting_component":"thread_stack","limiting_name":"main","tie_count":1,"since":"boot"},"physical":{"total_bytes":270336,"image_reserved_bytes":98304,"reserved_pct_x100":3721},"stacks":{"thread_count":7,"measured_count":6,"error_count":1,"total_bytes":12288,"used_high_water_bytes":4096,"max_pressure_pct_x100":4250,"max_pressure_thread":"main"}},"runtime":{"available":true,"reason":"","uptime_ms":12345,"uptime_seconds":12},"cpu":{"available":false,"reason":"thread_runtime_stats_disabled"}}}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["board_monitoring"]["temperature"]["available"], false);
        assert_eq!(
            got["board_monitoring"]["temperature"]["reason"],
            "no_zephyr_temperature_device"
        );
        assert_eq!(got["board_monitoring"]["heap"]["source"], "system_heap");
        assert_eq!(got["board_monitoring"]["memory"]["pressure_pct_x100"], 4250);
        assert_eq!(
            got["board_monitoring"]["memory"]["current_pressure"]["pressure_pct_x100"],
            3000
        );
        assert_eq!(
            got["board_monitoring"]["memory"]["peak_pressure"]["limiting_component"],
            "thread_stack"
        );
        assert_eq!(
            got["board_monitoring"]["memory"]["peak_pressure"]["since"],
            "boot"
        );
        assert_eq!(got["board_monitoring"]["memory"]["source"], "zephyr");
        assert_eq!(
            got["board_monitoring"]["memory"]["limiting_component"],
            "thread_stack"
        );
        assert_eq!(
            got["board_monitoring"]["memory"]["physical"]["total_bytes"],
            270336
        );
        assert_eq!(
            got["board_monitoring"]["memory"]["stacks"]["max_pressure_thread"],
            "main"
        );
        assert_eq!(got["board_monitoring"]["runtime"]["uptime_seconds"], 12);
    }

    #[test]
    fn status_json_preserves_old_board_monitoring_shape_without_memory() {
        let cli = Cli::parse_from(["cmd", "--json", "status"]);
        let client = FakeClient {
            response: r#"{"schema":"radxa-linkr-debugger.v1","ok":true,"command":"status","project":"radxa-linkr-debugger","board_monitoring":{"heap":{"available":true,"reason":"","source":"system_heap","allocated_bytes":2048,"total_bytes":8192}}}"#.to_string(),
            ..Default::default()
        };
        let tui = FakeTuiRunner::new(0);
        let mut stdout = Vec::new();
        let mut stderr = Vec::new();

        let code = execute_with_io(cli, &client, &tui, &mut stdout, &mut stderr).unwrap();
        assert_eq!(code, 0);
        let got: Value = serde_json::from_slice(&stdout).unwrap();
        assert_eq!(got["board_monitoring"]["heap"]["allocated_bytes"], 2048);
        assert!(got["board_monitoring"].get("memory").is_none());
    }

    fn temp_file_path(name: &str) -> std::path::PathBuf {
        let mut path = std::env::temp_dir();
        path.push(format!(
            "radxa-linkr-debugger-app-test-{name}-{}",
            std::process::id(),
        ));
        path
    }
}
