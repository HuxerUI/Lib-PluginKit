import SwiftUI

@main
struct WarmToneProvider: App {
    var body: some Scene {
        WindowGroup {
            VStack(alignment: .leading, spacing: 12) {
                Text("Warm Tone for Photo Studio").font(.title)
                Text("In Photo Studio, open Manage Extensions and enable Warm Tone.")
            }
            .padding()
        }
    }
}
