import ExtensionFoundation
import ExtensionKit
import PluginKit
import UIKit

extension AppExtensionPoint {
    @Definition static var photoStudioEffects: AppExtensionPoint {
        Name("photo-effects")
        UserInterface(false)
        Scope(restriction: .none)
    }
}

@objc(PhotoStudioIOS)
@MainActor
public final class PhotoStudioIOS: NSObject {
    @objc public static func start() { IOSPluginHost.start(at: .photoStudioEffects) }

    @objc public static func showExtensions() {
        let scene = UIApplication.shared.connectedScenes.compactMap { $0 as? UIWindowScene }
            .first { $0.activationState == .foregroundActive }
        guard var presenter = scene?.keyWindow?.rootViewController else { return }
        while let presented = presenter.presentedViewController { presenter = presented }
        presenter.present(EXAppExtensionBrowserViewController(), animated: true)
    }
}
