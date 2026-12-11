//! Windows Hypervisor Platform (WHP) abstraction layer.
//!
//! On Windows (`cfg(windows)`), [`WhpPartition`] calls Microsoft's `WinHvPlatform` API via the
//! `windows` crate (`WHvCreatePartition`, `WHvSetupPartition`, `WHvMapGpaRange`,
//! `WHvCreateVirtualProcessor`, `WHvRunVirtualProcessor`).
//!
//! On non-Windows hosts and in headless unit/benchmark runs, [`SimulatedWhpBackend`] provides a
//! deterministic in-process backend exercising the exact same GPA mapping, MMIO/PIO exit dispatch,
//! and shared-memory audio/GPU paths without requiring a Windows hypervisor.

use std::collections::BTreeMap;
use std::fmt;

/// Guest Physical Address range permissions (mirrors `WHV_MAP_GPA_RANGE_FLAGS`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct GpaFlags {
    pub read: bool,
    pub write: bool,
    pub execute: bool,
}

impl GpaFlags {
    pub const RWX: Self = Self { read: true, write: true, execute: true };
    pub const RW: Self = Self { read: true, write: true, execute: false };
    pub const RX: Self = Self { read: true, write: false, execute: true };
}

/// Decoded vCPU VM-exit reasons handled by WSM's lightweight run loop.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum VcpuExit {
    MemoryAccess {
        gpa: u64,
        is_write: bool,
        access_size: u8,
        data: u64,
        instruction_len: u8,
    },
    IoPortAccess {
        port: u16,
        is_write: bool,
        access_size: u8,
        rax: u64,
        instruction_len: u8,
    },
    Cpuid {
        rax: u32,
        rcx: u32,
        instruction_len: u8,
    },
    MsrAccess {
        msr: u32,
        is_write: bool,
        value: u64,
        instruction_len: u8,
    },
    Halt,
    Canceled,
    Unsupported(u32),
}

/// Minimal x86-64 architectural registers needed for boot & exit completion.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct VcpuRegs {
    pub rax: u64,
    pub rbx: u64,
    pub rcx: u64,
    pub rdx: u64,
    pub rip: u64,
    pub rsp: u64,
    pub rflags: u64,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct VmmError(pub String);

impl fmt::Display for VmmError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str(&self.0)
    }
}

impl std::error::Error for VmmError {}

/// Platform-agnostic hypervisor partition interface implemented by WHP on Windows.
pub trait HypervisorBackend: Send {
    fn backend_name(&self) -> &'static str;
    fn configure_processor_count(&mut self, vcpus: u32) -> Result<(), VmmError>;
    fn setup_partition(&mut self) -> Result<(), VmmError>;
    /// Maps a host virtual memory buffer into Guest Physical Address space.
    ///
    /// # Safety
    /// `host_ptr` must remain valid and allocated for `size` bytes until unmapped or dropped.
    unsafe fn map_gpa_range(
        &mut self,
        host_ptr: *mut u8,
        gpa: u64,
        size: u64,
        flags: GpaFlags,
    ) -> Result<(), VmmError>;
    fn unmap_gpa_range(&mut self, gpa: u64, size: u64) -> Result<(), VmmError>;
    fn create_vcpu(&mut self, vcpu_id: u32) -> Result<(), VmmError>;
    fn get_regs(&self, vcpu_id: u32) -> Result<VcpuRegs, VmmError>;
    fn set_regs(&mut self, vcpu_id: u32, regs: &VcpuRegs) -> Result<(), VmmError>;
    fn run_vcpu(&mut self, vcpu_id: u32) -> Result<VcpuExit, VmmError>;
    fn inject_msi(&mut self, vector: u32, dest_apic_id: u32) -> Result<(), VmmError>;
}

// ============================================================================
// Native Windows Hypervisor Platform (WinHvPlatform) Backend
// ============================================================================
#[cfg(windows)]
pub mod native {
    use super::*;
    use std::ffi::c_void;
    use windows::Win32::System::Hypervisor::{
        WHvCapabilityCodeExtendedVmExits, WHvCapabilityCodeHypervisorPresent, WHvCreatePartition,
        WHvCreateVirtualProcessor, WHvDeletePartition, WHvDeleteVirtualProcessor,
        WHvGetCapability, WHvGetVirtualProcessorRegisters, WHvMapGpaRange,
        WHvPartitionPropertyCodeExtendedVmExits, WHvPartitionPropertyCodeLocalApicEmulationMode,
        WHvPartitionPropertyCodeProcessorCount, WHvRequestInterrupt, WHvRunVirtualProcessor,
        WHvSetPartitionProperty, WHvSetVirtualProcessorRegisters, WHvSetupPartition,
        WHvUnmapGpaRange, WHV_CAPABILITY, WHV_INTERRUPT_CONTROL, WHV_MAP_GPA_RANGE_FLAGS,
        WHV_PARTITION_HANDLE, WHV_PARTITION_PROPERTY, WHV_REGISTER_NAME, WHV_REGISTER_VALUE,
        WHV_RUN_VP_EXIT_CONTEXT, WHV_RUN_VP_EXIT_REASON, WHvMapGpaRangeFlagExecute,
        WHvMapGpaRangeFlagRead, WHvMapGpaRangeFlagWrite, WHvRunVpExitReasonCanceled,
        WHvRunVpExitReasonMemoryAccess, WHvRunVpExitReasonX64Cpuid, WHvRunVpExitReasonX64Halt,
        WHvRunVpExitReasonX64IoPortAccess, WHvRunVpExitReasonX64MsrAccess,
        WHvX64InterruptDestinationModePhysical, WHvX64InterruptTriggerModeEdge,
        WHvX64InterruptTypeFixed, WHvX64LocalApicEmulationModeXApic, WHvX64RegisterRax,
        WHvX64RegisterRbx, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRflags,
        WHvX64RegisterRip, WHvX64RegisterRsp,
    };

    pub struct WhpBackend {
        handle: WHV_PARTITION_HANDLE,
        vcpus: Vec<u32>,
    }

    // WHV_PARTITION_HANDLE is a kernel handle safe to move across threads when externally synchronized.
    unsafe impl Send for WhpBackend {}

    impl WhpBackend {
        pub fn new() -> Result<Self, VmmError> {
            let mut cap = WHV_CAPABILITY::default();
            let mut written = 0u32;
            unsafe {
                WHvGetCapability(
                    WHvCapabilityCodeHypervisorPresent,
                    &mut cap as *mut _ as *mut c_void,
                    std::mem::size_of::<WHV_CAPABILITY>() as u32,
                    Some(&mut written),
                )
            }
            .map_err(|e| VmmError(format!("WHvGetCapability(HypervisorPresent) failed: {e}")))?;
            if unsafe { !cap.HypervisorPresent.as_bool() } {
                return Err(VmmError(
                    "Hyper-V / Windows Hypervisor Platform is not active on this host".into(),
                ));
            }
            let handle = unsafe { WHvCreatePartition() }
                .map_err(|e| VmmError(format!("WHvCreatePartition failed: {e}")))?;
            Ok(Self {
                handle,
                vcpus: Vec::new(),
            })
        }

        fn enable_extended_exits(&mut self) -> Result<(), VmmError> {
            // Query supported extended VM exits so Hyper-V / nested Hyper-V hosts only receive valid bits.
            let mut cap = WHV_CAPABILITY::default();
            let mut written = 0u32;
            let supported = if unsafe {
                WHvGetCapability(
                    WHvCapabilityCodeExtendedVmExits,
                    &mut cap as *mut _ as *mut c_void,
                    std::mem::size_of::<WHV_CAPABILITY>() as u32,
                    Some(&mut written),
                )
            }
            .is_ok()
            {
                unsafe { cap.ExtendedVmExits.AsUINT64 }
            } else {
                0
            };

            let desired = ((1u64 << 0) | (1u64 << 1)) & supported;
            if desired != 0 {
                let mut prop = WHV_PARTITION_PROPERTY::default();
                prop.ExtendedVmExits.AsUINT64 = desired;
                unsafe {
                    WHvSetPartitionProperty(
                        self.handle,
                        WHvPartitionPropertyCodeExtendedVmExits,
                        &prop as *const _ as *const c_void,
                        std::mem::size_of::<WHV_PARTITION_PROPERTY>() as u32,
                    )
                }
                .map_err(|e| VmmError(format!("WHvSetPartitionProperty(ExtendedVmExits) failed: {e}")))?;
            }

            // Enable Hyper-V xAPIC emulation when supported so WHvRequestInterrupt can deliver MSIs.
            let mut apic_prop = WHV_PARTITION_PROPERTY::default();
            apic_prop.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
            let _ = unsafe {
                WHvSetPartitionProperty(
                    self.handle,
                    WHvPartitionPropertyCodeLocalApicEmulationMode,
                    &apic_prop as *const _ as *const c_void,
                    std::mem::size_of::<WHV_PARTITION_PROPERTY>() as u32,
                )
            };
            Ok(())
        }
    }

    impl Drop for WhpBackend {
        fn drop(&mut self) {
            for &id in &self.vcpus {
                let _ = unsafe { WHvDeleteVirtualProcessor(self.handle, id) };
            }
            let _ = unsafe { WHvDeletePartition(self.handle) };
        }
    }

    impl HypervisorBackend for WhpBackend {
        fn backend_name(&self) -> &'static str {
            "WinHvPlatform (WHP)"
        }

        fn configure_processor_count(&mut self, vcpus: u32) -> Result<(), VmmError> {
            let mut prop = WHV_PARTITION_PROPERTY::default();
            prop.ProcessorCount = vcpus;
            unsafe {
                WHvSetPartitionProperty(
                    self.handle,
                    WHvPartitionPropertyCodeProcessorCount,
                    &prop as *const _ as *const c_void,
                    std::mem::size_of::<WHV_PARTITION_PROPERTY>() as u32,
                )
            }
            .map_err(|e| VmmError(format!("WHvSetPartitionProperty(ProcessorCount) failed: {e}")))?;
            self.enable_extended_exits()
        }

        fn setup_partition(&mut self) -> Result<(), VmmError> {
            unsafe { WHvSetupPartition(self.handle) }
                .map_err(|e| VmmError(format!("WHvSetupPartition failed: {e}")))
        }

        unsafe fn map_gpa_range(
            &mut self,
            host_ptr: *mut u8,
            gpa: u64,
            size: u64,
            flags: GpaFlags,
        ) -> Result<(), VmmError> {
            let mut raw = WHV_MAP_GPA_RANGE_FLAGS(0);
            if flags.read { raw |= WHvMapGpaRangeFlagRead; }
            if flags.write { raw |= WHvMapGpaRangeFlagWrite; }
            if flags.execute { raw |= WHvMapGpaRangeFlagExecute; }
            unsafe { WHvMapGpaRange(self.handle, host_ptr as *const c_void, gpa, size, raw) }
                .map_err(|e| VmmError(format!("WHvMapGpaRange(gpa=0x{gpa:x}, size=0x{size:x}) failed: {e}")))
        }

        fn unmap_gpa_range(&mut self, gpa: u64, size: u64) -> Result<(), VmmError> {
            unsafe { WHvUnmapGpaRange(self.handle, gpa, size) }
                .map_err(|e| VmmError(format!("WHvUnmapGpaRange(gpa=0x{gpa:x}) failed: {e}")))
        }

        fn create_vcpu(&mut self, vcpu_id: u32) -> Result<(), VmmError> {
            unsafe { WHvCreateVirtualProcessor(self.handle, vcpu_id, 0) }
                .map_err(|e| VmmError(format!("WHvCreateVirtualProcessor({vcpu_id}) failed: {e}")))?;
            self.vcpus.push(vcpu_id);
            Ok(())
        }

        fn get_regs(&self, vcpu_id: u32) -> Result<VcpuRegs, VmmError> {
            let names: [WHV_REGISTER_NAME; 7] = [
                WHvX64RegisterRax,
                WHvX64RegisterRbx,
                WHvX64RegisterRcx,
                WHvX64RegisterRdx,
                WHvX64RegisterRip,
                WHvX64RegisterRsp,
                WHvX64RegisterRflags,
            ];
            let mut vals = [WHV_REGISTER_VALUE::default(); 7];
            unsafe {
                WHvGetVirtualProcessorRegisters(
                    self.handle,
                    vcpu_id,
                    names.as_ptr(),
                    names.len() as u32,
                    vals.as_mut_ptr(),
                )
            }
            .map_err(|e| VmmError(format!("WHvGetVirtualProcessorRegisters failed: {e}")))?;
            unsafe {
                Ok(VcpuRegs {
                    rax: vals[0].Reg64,
                    rbx: vals[1].Reg64,
                    rcx: vals[2].Reg64,
                    rdx: vals[3].Reg64,
                    rip: vals[4].Reg64,
                    rsp: vals[5].Reg64,
                    rflags: vals[6].Reg64,
                })
            }
        }

        fn set_regs(&mut self, vcpu_id: u32, regs: &VcpuRegs) -> Result<(), VmmError> {
            let names: [WHV_REGISTER_NAME; 7] = [
                WHvX64RegisterRax,
                WHvX64RegisterRbx,
                WHvX64RegisterRcx,
                WHvX64RegisterRdx,
                WHvX64RegisterRip,
                WHvX64RegisterRsp,
                WHvX64RegisterRflags,
            ];
            let mut vals = [WHV_REGISTER_VALUE::default(); 7];
            vals[0].Reg64 = regs.rax;
            vals[1].Reg64 = regs.rbx;
            vals[2].Reg64 = regs.rcx;
            vals[3].Reg64 = regs.rdx;
            vals[4].Reg64 = regs.rip;
            vals[5].Reg64 = regs.rsp;
            vals[6].Reg64 = regs.rflags;
            unsafe {
                WHvSetVirtualProcessorRegisters(
                    self.handle,
                    vcpu_id,
                    names.as_ptr(),
                    names.len() as u32,
                    vals.as_ptr(),
                )
            }
            .map_err(|e| VmmError(format!("WHvSetVirtualProcessorRegisters failed: {e}")))
        }

        fn run_vcpu(&mut self, vcpu_id: u32) -> Result<VcpuExit, VmmError> {
            let mut ctx = WHV_RUN_VP_EXIT_CONTEXT::default();
            unsafe {
                WHvRunVirtualProcessor(
                    self.handle,
                    vcpu_id,
                    &mut ctx as *mut _ as *mut c_void,
                    std::mem::size_of::<WHV_RUN_VP_EXIT_CONTEXT>() as u32,
                )
            }
            .map_err(|e| VmmError(format!("WHvRunVirtualProcessor({vcpu_id}) failed: {e}")))?;

            let insn_len = ctx.VpContext._bitfield & 0x0F;
            let reason: WHV_RUN_VP_EXIT_REASON = ctx.ExitReason;
            unsafe {
                if reason == WHvRunVpExitReasonMemoryAccess {
                    let m = ctx.Anonymous.MemoryAccess;
                    let is_write = (m.AccessInfo.AsUINT32 & 0x3) == 1;
                    Ok(VcpuExit::MemoryAccess {
                        gpa: m.Gpa,
                        is_write,
                        access_size: 4,
                        data: 0,
                        instruction_len: insn_len,
                    })
                } else if reason == WHvRunVpExitReasonX64IoPortAccess {
                    let io = ctx.Anonymous.IoPortAccess;
                    let info = io.AccessInfo.AsUINT32;
                    Ok(VcpuExit::IoPortAccess {
                        port: io.PortNumber,
                        is_write: (info & 0x1) != 0,
                        access_size: ((info >> 1) & 0x7) as u8,
                        rax: io.Rax,
                        instruction_len: insn_len,
                    })
                } else if reason == WHvRunVpExitReasonX64Cpuid {
                    let c = ctx.Anonymous.CpuidAccess;
                    Ok(VcpuExit::Cpuid {
                        rax: c.Rax as u32,
                        rcx: c.Rcx as u32,
                        instruction_len: insn_len,
                    })
                } else if reason == WHvRunVpExitReasonX64MsrAccess {
                    let msr = ctx.Anonymous.MsrAccess;
                    Ok(VcpuExit::MsrAccess {
                        msr: msr.MsrNumber,
                        is_write: (msr.AccessInfo.AsUINT32 & 0x1) != 0,
                        value: (msr.Rdx << 32) | (msr.Rax as u32 as u64),
                        instruction_len: insn_len,
                    })
                } else if reason == WHvRunVpExitReasonX64Halt {
                    Ok(VcpuExit::Halt)
                } else if reason == WHvRunVpExitReasonCanceled {
                    Ok(VcpuExit::Canceled)
                } else {
                    Ok(VcpuExit::Unsupported(reason.0 as u32))
                }
            }
        }

        fn inject_msi(&mut self, vector: u32, dest_apic_id: u32) -> Result<(), VmmError> {
            let ctrl = WHV_INTERRUPT_CONTROL {
                _bitfield: (WHvX64InterruptTypeFixed.0 as u64 & 0xFF)
                    | ((WHvX64InterruptDestinationModePhysical.0 as u64 & 0xF) << 8)
                    | ((WHvX64InterruptTriggerModeEdge.0 as u64 & 0xF) << 12),
                Destination: dest_apic_id,
                Vector: vector,
            };
            unsafe {
                WHvRequestInterrupt(
                    self.handle,
                    &ctrl as *const WHV_INTERRUPT_CONTROL,
                    std::mem::size_of::<WHV_INTERRUPT_CONTROL>() as u32,
                )
            }
            .map_err(|e| VmmError(format!("WHvRequestInterrupt(vec={vector}) failed: {e}")))
        }
    }
}

// ============================================================================
// Portable Simulated WHP Backend (for headless CI, Linux dev, and benchmarks)
// ============================================================================
#[derive(Clone, Debug)]
pub struct MappedRegionInfo {
    pub gpa: u64,
    pub size: u64,
    pub flags: GpaFlags,
}

pub struct SimulatedWhpBackend {
    pub processor_count: u32,
    pub setup_done: bool,
    pub mapped_regions: BTreeMap<u64, MappedRegionInfo>,
    pub vcpu_regs: BTreeMap<u32, VcpuRegs>,
    pub scripted_exits: Vec<VcpuExit>,
    pub msi_count: u64,
    exit_cursor: usize,
}

impl SimulatedWhpBackend {
    pub fn new() -> Self {
        Self {
            processor_count: 0,
            setup_done: false,
            mapped_regions: BTreeMap::new(),
            vcpu_regs: BTreeMap::new(),
            scripted_exits: Vec::new(),
            msi_count: 0,
            exit_cursor: 0,
        }
    }

    pub fn push_exit(&mut self, exit: VcpuExit) {
        self.scripted_exits.push(exit);
    }
}

impl Default for SimulatedWhpBackend {
    fn default() -> Self {
        Self::new()
    }
}

impl HypervisorBackend for SimulatedWhpBackend {
    fn backend_name(&self) -> &'static str {
        "SimulatedWHP (Portable Test/Bench)"
    }

    fn configure_processor_count(&mut self, vcpus: u32) -> Result<(), VmmError> {
        if vcpus == 0 || vcpus > 64 {
            return Err(VmmError(format!("invalid vcpu count: {vcpus}")));
        }
        self.processor_count = vcpus;
        Ok(())
    }

    fn setup_partition(&mut self) -> Result<(), VmmError> {
        if self.processor_count == 0 {
            return Err(VmmError("processor_count must be configured before setup".into()));
        }
        self.setup_done = true;
        Ok(())
    }

    unsafe fn map_gpa_range(
        &mut self,
        _host_ptr: *mut u8,
        gpa: u64,
        size: u64,
        flags: GpaFlags,
    ) -> Result<(), VmmError> {
        if size == 0 || (gpa & 0xFFF) != 0 || (size & 0xFFF) != 0 {
            return Err(VmmError(format!(
                "GPA mapping must be 4 KiB page-aligned: gpa=0x{gpa:x}, size=0x{size:x}"
            )));
        }
        self.mapped_regions.insert(gpa, MappedRegionInfo { gpa, size, flags });
        Ok(())
    }

    fn unmap_gpa_range(&mut self, gpa: u64, _size: u64) -> Result<(), VmmError> {
        self.mapped_regions.remove(&gpa);
        Ok(())
    }

    fn create_vcpu(&mut self, vcpu_id: u32) -> Result<(), VmmError> {
        if !self.setup_done {
            return Err(VmmError("partition not set up".into()));
        }
        if vcpu_id >= self.processor_count {
            return Err(VmmError(format!("vcpu_id {vcpu_id} out of range")));
        }
        self.vcpu_regs.insert(vcpu_id, VcpuRegs::default());
        Ok(())
    }

    fn get_regs(&self, vcpu_id: u32) -> Result<VcpuRegs, VmmError> {
        self.vcpu_regs
            .get(&vcpu_id)
            .copied()
            .ok_or_else(|| VmmError(format!("unknown vcpu {vcpu_id}")))
    }

    fn set_regs(&mut self, vcpu_id: u32, regs: &VcpuRegs) -> Result<(), VmmError> {
        if !self.vcpu_regs.contains_key(&vcpu_id) {
            return Err(VmmError(format!("unknown vcpu {vcpu_id}")));
        }
        self.vcpu_regs.insert(vcpu_id, *regs);
        Ok(())
    }

    fn run_vcpu(&mut self, _vcpu_id: u32) -> Result<VcpuExit, VmmError> {
        if self.exit_cursor < self.scripted_exits.len() {
            let ex = self.scripted_exits[self.exit_cursor].clone();
            self.exit_cursor += 1;
            Ok(ex)
        } else {
            Ok(VcpuExit::Halt)
        }
    }

    fn inject_msi(&mut self, _vector: u32, _dest_apic_id: u32) -> Result<(), VmmError> {
        self.msi_count += 1;
        Ok(())
    }
}
