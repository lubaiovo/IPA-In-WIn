import Foundation
import StoreKit

// An idle updates stream is expected. Check that the consumer can be cancelled.
@_cdecl("storeProbe")
public func storeProbe(_ index: Int32, _ reply: @escaping @convention(c) (UnsafePointer<CChar>, UnsafePointer<CChar>) -> Void) {
    Task {
        let name = ["products2", "entitlements", "appTransaction", "updates"][Int(index)]
        func send(_ text: String) {
            name.withCString { key in text.withCString { reply(key, $0) } }
        }
        do {
            switch index {
            case 0:
                let products = try await Product.products(for: ["dev.ipaworkbench.coins"])
                send("products=\(products.count)")
            case 1:
                var count = 0
                for await _ in Transaction.currentEntitlements { count += 1 }
                send("count=\(count)")
            case 2:
                switch try await AppTransaction.shared {
                case .verified: send("unexpected verified transaction")
                case .unverified(_, let error): send("unverified \(error)")
                }
            default:
                let listener = Task {
                    for await _ in Transaction.updates { return "unexpected update" }
                    return Task.isCancelled ? "cancelled" : "ended"
                }
                try await Task.sleep(nanoseconds: 500_000_000)
                listener.cancel()
                send(await listener.value)
            }
        } catch {
            let failure = error as NSError
            send("\(failure.domain)/\(failure.code) \(error)")
        }
    }
}
