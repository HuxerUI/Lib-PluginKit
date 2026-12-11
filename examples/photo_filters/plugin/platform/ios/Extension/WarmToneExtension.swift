import ExtensionFoundation
import PluginKit

@main
struct WarmToneExtension: AppExtension {
    @AppExtensionPoint.Bind
    var extensionPoint: AppExtensionPoint {
        AppExtensionPoint.Identifier(host: "org.huxerui.lib.pluginkit.preview", name: "photo-effects")
    }

    var configuration: some AppExtensionConfiguration {
        IOSPluginExtension.configuration { directory, executable, data in
            hpk_warm_tone_configure(directory, executable, data)
        }
    }
}
