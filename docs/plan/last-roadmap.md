# SchOS — The Last Roadmap
### The Road Towards a Complete Operating System

**Revised edition — November 2026**

[Implementation status](roadmap.md)

## 1. Introduction

SchOS has reached a stage where the primary objective is no longer continuous feature expansion, but the completion, refinement, and stabilization of its existing architecture.

The Last Roadmap defines the remaining major development objectives required to transform SchOS into a complete, reliable, and practical operating system suitable for everyday use.

This revision introduces a significant change to the graphical architecture of SchOS: the adoption of XPrism and the development of SchWM and SchDE as native X11-based desktop components.

The roadmap establishes the final major development scope while allowing necessary architectural improvements, bug fixes, security enhancements, and compatibility work.

## 2. SchIFT Kernel

The SchIFT kernel must continue to mature into a reliable foundation for the operating system.

Remaining objectives include:

- Improving kernel stability and reliability.
- Completing missing kernel subsystems required by the roadmap.
- Improving memory management.
- Implementing swap and paging.
- Improving process and thread scheduling.
- Improving synchronization primitives.
- Eliminating race conditions, deadlocks, and memory leaks.
- Improving interrupt handling.
- Improving SMP stability and scalability.
- Refining device management.
- Improving kernel debugging and diagnostic facilities.
- Reducing unnecessary overhead.
- Validating kernel behavior under sustained workloads and memory pressure.

Existing subsystems should be refined rather than replaced without a clear technical justification.

## 3. LKL — Linux's Drivers in a Process

LKL is the SchOS hardware compatibility strategy: Linux itself, built from source as a library, running in an ordinary SchOS process that reaches its devices through `/dev/pci` and `/dev/netdev`. The drivers are Linux's own, compiled against Linux's own API, so SchOS maintains only the host side.

Its purpose is to allow SchOS to utilize existing Linux kernel drivers without requiring the SchIFT kernel itself to become a Linux kernel.

Already working: the PCI host, DMA and interrupts over `/dev/pci`, firmware read from SchOS's `/lib/firmware` on demand, matching devices through Linux's own alias table, `modprobe.d`, one shared Linux for every card, and `schdrv` downloading firmware through apk.

Remaining development includes:

- Running amdgpu on physical hardware.
- Exposing Linux's KMS and render nodes as SchOS's `/dev/dri`.
- Wireless and Bluetooth drivers and their userland interfaces.
- Driver suspend, resume, and hibernation through LKL.
- Restarting a crashed LKL without losing the display.
- Testing drivers on physical hardware.

LKL must become a dependable hardware compatibility layer rather than an experimental driver execution environment.

## 4. Graphics and GPU Support

Hardware-accelerated graphics remains one of the most important objectives of SchOS.

### AMD Graphics

- Complete AMDGPU compatibility through LKL.
- Resolve remaining Linux KPI requirements.
- Complete GPU firmware initialization.
- Support integrated and dedicated AMD GPUs.
- Implement reliable display initialization.
- Support hardware-accelerated OpenGL and Vulkan.
- Validate AMDGPU operation on physical hardware.

### NVIDIA Graphics

- Implement Nouveau compatibility.
- Support GSP firmware on supported GPUs.
- Enable Vulkan acceleration through NVK.
- Investigate NVIDIA Open Kernel Modules as an additional future driver option.
- Support dedicated NVIDIA GPUs in hybrid graphics configurations.

### Graphics Infrastructure

- Complete DRM/KMS compatibility.
- Improve atomic modesetting support.
- Support GPU buffer sharing and synchronization.
- Support DMA-BUF where required.
- Support multiple GPUs.
- Support PRIME rendering and offloading.
- Improve GPU memory management.
- Improve GPU power management.
- Complete the transition from the UEFI framebuffer to native GPU-controlled displays.
- Support reliable GPU recovery and device lifecycle management.

The objective is a modern graphics infrastructure capable of supporting accelerated desktop applications, games, multimedia, and graphical environments.

## 5. XPrism Integration

XPrism will become the primary graphical display server of SchOS.

XPrism is an independent, modernized X11 display server derived from XLibre, targeting Linux, BSD, SchOS, and other compatible Unix-like operating systems.

Its adoption replaces the previous plan of building the primary SchOS desktop around a native Wayland compositor.

### Integration Objectives

- Build and run XPrism natively on SchOS.
- Implement the SchOS backend for the XPrism Platform Abstraction Layer.
- Integrate XPrism with SchIFT and LKL.
- Integrate native device and session management.
- Validate DRM/KMS compatibility.
- Enable hardware-accelerated rendering.
- Validate OpenGL and Vulkan applications.
- Support multiple displays and GPUs.
- Support independent display refresh rates.
- Validate frame pacing, VSync, and VRR.
- Support display hotplugging and reconfiguration.
- Integrate XPrism's built-in compositor.
- Integrate XPRISM-SCENE.
- Integrate XPRISM-COLOR.
- Support color management, wide gamut, HDR, and EDR where supported by hardware.

### Security Integration

SchOS should take advantage of XPrism's native security architecture.

This includes:

- Application namespaces.
- Application isolation.
- Launcher-assigned application identities.
- Capability-based permissions.
- Screen and window capture permissions.
- Input injection and monitoring permissions.
- Clipboard access permissions.
- Runtime permission management.
- Integration with desktop authorization interfaces.

Graphical security restrictions must be enforced by the display server rather than relying exclusively on desktop applications.

### WX11

WX11 will provide compatibility with native Wayland applications.

Wayland applications should appear as ordinary windows within the SchOS desktop, without requiring a separate Wayland desktop session.

WX11 integration should preserve application isolation and the XPrism permission model.

### Project Independence

XPrism must remain an independent project.

Although it will serve as the primary display server of SchOS, its development must not become dependent on SchOS, SchWM, or SchDE.

Only the integration work necessary for SchOS belongs to this roadmap. The complete independent XPrism development roadmap remains outside its scope.

## 6. SchWM — SchOS Window Manager

SchWM replaces the previously planned NXWM.

It will be developed from the ground up as an X11 window manager, designed primarily for XPrism while preserving standard X11 interoperability wherever practical.

Unlike the previous Wayland-based architecture, SchWM will not be responsible for implementing an entire display server or hardware rendering pipeline.

XPrism will handle composition, rendering, display scheduling, color management, and graphical security.

SchWM will handle window management and desktop interaction.

### Responsibilities

- Window placement.
- Window movement and resizing.
- Window focus and activation.
- Window stacking.
- Window decorations.
- Virtual desktops and workspaces.
- Window snapping.
- Tiling and floating window management.
- Fullscreen and maximized windows.
- Multi-monitor window management.
- Keyboard shortcuts.
- Application switching.
- Window state management.
- Desktop interaction policies.

### XPrism Integration

SchWM should utilize XPRISM-SCENE to control:

- Window shadows.
- Rounded corners.
- Background blur.
- Window opacity.
- Window transformations.
- Window animations.
- Other supported visual effects.

SchWM should define the appearance and behavior of windows without unnecessarily duplicating the compositor already provided by XPrism.

Standard ICCCM and EWMH compatibility should be maintained wherever applicable.

## 7. SchDE — SchOS Desktop Environment

SchDE replaces the previously planned NXDE.

It will be developed as a new X11-based desktop environment built around SchWM, XPrism, and the Icyus design language.

The transition from NXDE to SchDE represents an architectural redesign rather than a simple name change.

Existing NXProjects components may be reused, adapted, replaced, or removed according to their suitability for the new architecture.

### Desktop Components

SchDE should provide:

- Application launching.
- Desktop and workspace management.
- System settings.
- Display configuration.
- Network configuration.
- Audio controls.
- Power management.
- Notifications.
- Session management.
- Theme management.
- Application permission management.
- System status information.
- File management.
- Integration with native SchOS applications.

### MicroDock

MicroDock will remain the primary application-oriented desktop component.

Its responsibilities include:

- Application launching.
- Pinned applications.
- Running applications.
- Application switching.
- Application state indicators.
- Trash integration.

MicroDock should remain focused on applications rather than becoming a conventional system panel.

### Status Capsule

Status Capsule will provide system status information and quick access to system controls.

Its responsibilities include:

- Date and time.
- Network status.
- Bluetooth status.
- Battery and power information.
- Audio controls.
- Display brightness.
- Quick system settings.
- Session and power actions.

Status Capsule should remain visually and functionally separate from MicroDock.

### Workspace

Workspace will serve as the native graphical file manager.

Its development should include:

- Reliable file operations.
- Directory navigation.
- Column-based navigation.
- File previews.
- File selection and drag-and-drop.
- Storage device integration.
- SchFS integration.
- Application bundle integration.
- Consistent Icyus styling.

### Application Bundles

SchDE should support the planned `.app` application bundle architecture.

Application bundles should provide a structured mechanism for distributing applications together with their executables, resources, icons, and metadata.

Application identity and launcher integration should be compatible with the SchOS and XPrism security architecture.

## 8. Icyus Design Language

Icyus will remain the primary visual design language of SchOS.

It should provide a consistent visual identity across SchWM, SchDE, system applications, and graphical utilities.

Remaining objectives include:

- Consistent visual components.
- Light and dark appearance.
- Configurable accent colors.
- Crystal and Glacial geometry.
- Transparency and material effects.
- Consistent window decorations.
- Typography.
- Animations and transitions.
- Reduced-motion support.
- Accessibility.
- Theme configuration and live updates.

XPrism's built-in compositor should provide the underlying graphical effects required by Icyus wherever possible.

Visual consistency should not come at the expense of performance, readability, or usability.

## 9. Wireless Networking and Bluetooth

SchOS must provide practical wireless connectivity.

### Wi-Fi

- Support compatible wireless network drivers.
- Support required device firmware.
- Integrate wireless networking with the network stack.
- Support network discovery and connection management.
- Support common wireless authentication mechanisms.
- Support reconnection and network switching.
- Integrate Wi-Fi management into SchDE.

### Bluetooth

- Support Bluetooth controllers.
- Implement the required Bluetooth infrastructure.
- Support device discovery and pairing.
- Support Bluetooth keyboards and mice.
- Support Bluetooth audio where feasible.
- Integrate Bluetooth management into SchDE.
- Validate Bluetooth operation on physical hardware.

## 10. Laptop and Hardware Support

SchOS should provide a complete experience on modern laptops and desktop computers.

Remaining objectives include:

- Touchpad support.
- Multi-touch and gesture support.
- Reliable scrolling.
- Function keys.
- Keyboard backlight controls.
- Display brightness controls.
- Battery monitoring.
- AC adapter detection.
- Lid detection.
- ACPI event handling.
- Thermal management.
- CPU power management.
- GPU power management.
- Reliable shutdown and restart.
- Hardware-specific compatibility fixes.

Hardware support should prioritize modern systems and documented interfaces rather than unnecessary historical compatibility.

## 11. Suspend, Hibernation, and Power Management

The existing SchOS hibernation infrastructure must be refined and validated.

Remaining objectives include:

- Improving suspend and resume.
- Improving hibernation reliability.
- Validating compressed hibernation images.
- Improving storage reliability during hibernation.
- Validating device freeze and restore mechanisms.
- Validating LKL driver restoration.
- Supporting reliable GPU restoration.
- Supporting network device restoration.
- Supporting wireless device restoration.
- Testing repeated suspend and hibernation cycles.
- Testing power management on physical laptops.
- Integrating power management with SchDE.

Successful operation in virtual machines must be followed by physical hardware validation.

## 12. SchFS — Native Filesystem

SchFS must continue to mature into a reliable production-oriented filesystem.

Existing architectural features, including copy-on-write, checksums, B-trees, extents, and snapshots, should be preserved and refined.

Remaining objectives include:

- Improving filesystem correctness.
- Completing remaining filesystem compatibility tests.
- Improving crash consistency.
- Improving transaction reliability.
- Improving allocation and recovery mechanisms.
- Improving snapshot reliability.
- Validating data durability.
- Testing unexpected power loss.
- Testing damaged filesystem images.
- Expanding fuzz testing.
- Improving filesystem performance.
- Improving mount and recovery performance.
- Improving filesystem checking and repair tools.
- Maintaining compatibility between the native and FUSE implementations.

Data integrity must take priority over performance improvements.

Filesystem changes must be accompanied by appropriate regression testing.

## 13. Linux Application Compatibility

Linux application compatibility remains a central objective of SchOS.

The existing Linux-compatible syscall ABI should be expanded and refined according to practical software requirements.

Remaining objectives include:

- Implementing required missing syscalls.
- Correcting incomplete syscall semantics.
- Improving process and signal compatibility.
- Improving memory mapping compatibility.
- Improving synchronization and threading compatibility.
- Improving networking compatibility.
- Improving device interface compatibility.
- Improving compatibility with graphical applications.
- Improving compatibility with development tools.
- Improving compatibility with games and multimedia software.
- Stabilizing the Alpine-based userland.
- Expanding automated ABI regression tests.

Compatibility work should focus on actual application requirements rather than implementing interfaces solely to increase syscall counts.

## 14. Additional CPU Architectures

SchOS should expand beyond its original x86-64 architecture.

### ARM64

- Complete the existing architecture implementation.
- Integrate ARM64 with the main kernel.
- Complete exception and interrupt handling.
- Complete memory management integration.
- Implement timer and scheduling support.
- Support multiprocessing.
- Implement platform initialization.
- Support required hardware description mechanisms.
- Validate operation in QEMU.
- Validate operation on physical ARM64 hardware, including Raspberry Pi 400 where feasible.

### RISC-V 64

- Complete the existing architecture implementation.
- Integrate RISC-V with the main kernel.
- Complete trap and interrupt handling.
- Complete memory management integration.
- Implement timer and scheduling support.
- Support multiprocessing.
- Implement platform initialization.
- Validate operation in QEMU.
- Validate operation on suitable physical hardware where available.

Architecture-specific code should remain isolated from architecture-independent kernel subsystems.

Portability must extend beyond the kernel to LKL, SchFS, XPrism, SchWM, SchDE, and the userland wherever technically feasible.

## 15. System Integration

All major SchOS components must operate together as a coherent operating system.

This includes:

- SchIFT.
- LKL.
- SchFS.
- Linux compatibility infrastructure.
- XPrism.
- WX11.
- SchWM.
- SchDE.
- Icyus.
- Native system applications.
- System services.
- Installation and recovery infrastructure.

Remaining integration work includes:

- Reliable system startup.
- Reliable graphical session startup.
- System service lifecycle management.
- Application lifecycle management.
- Consistent system configuration.
- Consistent permission management.
- Device discovery and management.
- System-wide logging.
- Error reporting.
- Recovery mechanisms.
- Clean system shutdown.

Individual components should remain modular, with clearly defined responsibilities and interfaces.

## 16. Installation, Updates, and Recovery

SchOS must provide a reliable installation and maintenance experience.

Remaining objectives include:

- Stabilizing the graphical installer.
- Improving storage device detection.
- Improving partition management.
- Validating UEFI boot configuration.
- Improving installation error handling.
- Supporting reliable system updates.
- Validating update compatibility.
- Providing recovery tools.
- Investigating snapshot-assisted system recovery.
- Testing installation on different hardware configurations.

The operating system should be maintainable without requiring manual kernel-level troubleshooting during ordinary use.

## 17. Final Stabilization

After the major development objectives have been completed, SchOS should enter its final stabilization phase.

This phase should prioritize:

- Critical bug fixes.
- Security auditing.
- Memory safety.
- Data integrity.
- Hardware compatibility.
- Application compatibility.
- Performance optimization.
- Long-duration stability testing.
- Regression testing.
- Physical hardware validation.
- Documentation.
- Release preparation.

New functionality should not be introduced during stabilization unless it is required to resolve an existing blocker.

## 18. Roadmap Rules and Exceptions

The Last Roadmap establishes the final major development scope of SchOS.

It is not intended to prevent necessary engineering work.

Changes outside the explicitly listed objectives remain permitted when required to address:

- Critical bugs.
- Security vulnerabilities.
- Data corruption.
- Architectural flaws.
- Performance regressions.
- Hardware compatibility blockers.
- Software compatibility blockers.
- Unexpected technical limitations.
- Essential missing infrastructure.
- Necessary refactoring.
- Problems preventing the completion of existing roadmap objectives.

Minor improvements, maintenance, documentation, and ordinary bug fixes may continue throughout development.

Development priorities and implementation order may change according to technical dependencies and newly discovered requirements.

However, additional major features should not be introduced merely because they are interesting or technically possible.

Independent projects, including XPrism, may continue to evolve according to their own development roadmaps.

## 19. Completion Criteria

SchOS should be considered ready for its intended release when:

- The kernel is sufficiently stable for everyday operation.
- Supported hardware operates reliably.
- Hardware-accelerated graphics are functional on supported configurations.
- Networking and essential laptop functionality are available.
- Suspend and hibernation are reliable on validated hardware.
- SchFS provides dependable data storage.
- Linux application compatibility satisfies practical user requirements.
- XPrism provides a stable graphical foundation.
- SchWM and SchDE provide a coherent desktop experience.
- Installation, maintenance, and recovery are reliable.
- Major security and stability issues have been resolved.
- Supported features and remaining limitations are properly documented.

Completion does not require supporting every existing hardware device, application, or historical technology.

It requires delivering a reliable and coherent operating system within its defined scope.

## 20. Final Statement

SchOS has evolved from an experimental operating system into a project with its own kernel, filesystem, driver compatibility infrastructure, graphical architecture, and desktop vision.

The remaining work should focus on bringing these components together, resolving their limitations, and transforming them into a dependable operating system.

The adoption of XPrism and the introduction of SchWM and SchDE establish a new graphical direction for SchOS, combining modern graphics, native security, X11 compatibility, and support for Wayland applications through WX11.

The objective is not endless expansion.

**The goal is no longer to make SchOS bigger. The goal is to make SchOS complete, reliable, and ready for everyday use.**

---

**SchOS — The Last Roadmap**

*Complete. Refine. Stabilize. Release.*
