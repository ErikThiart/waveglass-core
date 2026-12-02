// swift-tools-version:5.9
// Swift Package Manager support: lets Swift apps depend on libmsi2500 directly.
import PackageDescription

let package = Package(
    name: "msi2500",
    platforms: [.macOS(.v12)],
    products: [
        .library(name: "MSI2500", targets: ["MSI2500"]),
    ],
    targets: [
        .systemLibrary(
            name: "CLibUSB",
            path: "swift/CLibUSB",
            pkgConfig: "libusb-1.0",
            providers: [.brew(["libusb"]), .apt(["libusb-1.0-0-dev"])]
        ),
        .target(
            name: "MSI2500",
            dependencies: ["CLibUSB"],
            path: ".",
            exclude: ["tools", "tests", "docs", "build", "dist", "captures", "swift",
                      "Makefile", "README.md", "CHANGELOG.md", "LICENSE", "libmsi2500.pc.in", ".github"],
            sources: ["src/msi2500.c", "src/core.c", "src/dsp.c"],
            publicHeadersPath: "include",
            cSettings: [.define("_DEFAULT_SOURCE")],
            linkerSettings: [.linkedFramework("Accelerate", .when(platforms: [.macOS]))]
        ),
    ]
)
