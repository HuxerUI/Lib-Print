// swift-tools-version: 5.9

import PackageDescription

let package = Package(
    name: "Print",
    platforms: [
        .iOS(.v15),
    ],
    products: [
        .library(
            name: "Print",
            targets: ["Print"]
        ),
    ],
    targets: [
        .target(name: "Print"),
    ]
)
