// Boot a raw disk with Apple's Virtualization framework: EFI, nested
// virtualization, NAT, and the serial console on standard input and output.
// Aurora's kernel has no ACPI, which is all that Apple's EFI describes the VM
// with. Given a kernel, start it directly with a device tree instead.
// usage: vm DISK VARIABLE_STORE [KERNEL INITRD COMMAND_LINE]
import Foundation
import Virtualization

setvbuf(stdout, nil, _IONBF, 0)
let arguments = CommandLine.arguments
let configuration = VZVirtualMachineConfiguration()
configuration.cpuCount = 4
configuration.memorySize = 3 << 30
let platform = VZGenericPlatformConfiguration()
FileHandle.standardError.write("nested virtualization: \(VZGenericPlatformConfiguration.isNestedVirtualizationSupported)\n".data(using: .utf8)!)
platform.isNestedVirtualizationEnabled = VZGenericPlatformConfiguration.isNestedVirtualizationSupported
    && ProcessInfo.processInfo.environment["NESTED"] != "0"
configuration.platform = platform
if arguments.count > 5 {
    let direct = VZLinuxBootLoader(kernelURL: URL(fileURLWithPath: arguments[3]))
    direct.initialRamdiskURL = URL(fileURLWithPath: arguments[4])
    direct.commandLine = arguments[5]
    configuration.bootLoader = direct
} else {
let loader = VZEFIBootLoader()
let store = URL(fileURLWithPath: arguments[2])
loader.variableStore = FileManager.default.fileExists(atPath: store.path)
    ? VZEFIVariableStore(url: store) : try VZEFIVariableStore(creatingVariableStoreAt: store)
configuration.bootLoader = loader
}
let disk = try VZDiskImageStorageDeviceAttachment(url: URL(fileURLWithPath: arguments[1]), readOnly: false)
configuration.storageDevices = [VZVirtioBlockDeviceConfiguration(attachment: disk)]
let network = VZVirtioNetworkDeviceConfiguration()
network.attachment = VZNATNetworkDeviceAttachment()
configuration.networkDevices = [network]
configuration.entropyDevices = [VZVirtioEntropyDeviceConfiguration()]
let serial = VZVirtioConsoleDeviceSerialPortConfiguration()
serial.attachment = VZFileHandleSerialPortAttachment(
    fileHandleForReading: FileHandle.standardInput, fileHandleForWriting: FileHandle.standardOutput)
configuration.serialPorts = [serial]
try configuration.validate()

class Delegate: NSObject, VZVirtualMachineDelegate {
    func guestDidStop(_ machine: VZVirtualMachine) { exit(0) }
    func virtualMachine(_ machine: VZVirtualMachine, didStopWithError error: Error) {
        FileHandle.standardError.write("stopped: \(error)\n".data(using: .utf8)!); exit(1)
    }
}
let delegate = Delegate()
let machine = VZVirtualMachine(configuration: configuration)
machine.delegate = delegate
machine.start { result in
    if case .failure(let error) = result {
        FileHandle.standardError.write("start failed: \(error)\n".data(using: .utf8)!); exit(1)
    }
}
RunLoop.main.run()
