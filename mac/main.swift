import AppKit

// Only one at a time: a second copy hands its request over and leaves.
let delegate = App()
NSApplication.shared.delegate = delegate
NSApplication.shared.run()
