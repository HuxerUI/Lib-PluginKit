// swift-tools-version: 6.2

import PackageDescription

let package = Package(
    name: "Lib-PluginKit",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "PluginKit",
            targets: ["PluginKit"]
        ),
    ],
    targets: [
        .target(name: "PluginKitBridge"),
        .target(name: "PluginKit", dependencies: ["PluginKitBridge"]),
    ],
    swiftLanguageModes: [.v5]
)
