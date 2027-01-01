// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The app's one way to send anything: a bundle, once, because the user pressed the button (PianoFeedbackModel.submit).
// It also asks the same server for the users' group (PianoCommunity.swift), a question that carries nothing.
import Foundation

enum PianoFeedbackError: Error, Equatable {
  case notConfigured, offline, refused(Int)

  var text: String {
    switch self {
    case .notConfigured: PianoL10n.s(en: "Online feedback is not open yet", zh: "在线提交尚未开通")
    case .offline: PianoL10n.s(en: "Could not reach the feedback service", zh: "暂时连不上反馈服务")
    case .refused(503): PianoL10n.s(en: "The feedback service is full today", zh: "反馈服务今天已满")
    case .refused(let status): PianoL10n.s(en: "The feedback service refused it (\(status))", zh: "反馈服务没有接收（\(status)）")
    }
  }
}

struct PianoFeedbackClient {
  var endpoint = kPianoFeedbackEndpoint   // tooling/feedback/endpoint, by compile-panel.sh

  var timeout: TimeInterval = 60

  private final class NoRedirect: NSObject, URLSessionTaskDelegate {
    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse, newRequest request: URLRequest,
                    completionHandler: @escaping @Sendable (URLRequest?) -> Void) { completionHandler(nil) }
  }

  private static func request(to path: String, endpoint: String) throws -> URLRequest {
    guard let base = URL(string: endpoint), let host = base.host, base.scheme == "https" || host == "127.0.0.1" else { throw PianoFeedbackError.notConfigured }
    var request = URLRequest(url: base.appendingPathComponent(path), timeoutInterval: 60)
    request.setValue("PianoMonitor", forHTTPHeaderField: "User-Agent")   // not the system's own, which tells versions and model
    return request
  }

  static func request(_ bundle: PianoFeedbackBundle, endpoint: String) throws -> URLRequest {
    var request = try Self.request(to: "v1/feedback", endpoint: endpoint)
    let boundary = "piano-" + UUID().uuidString
    var body = Data()
    func part(_ head: String, _ data: Data) {
      body.append(Data("--\(boundary)\r\nContent-Disposition: form-data; \(head)\r\n\r\n".utf8))
      body.append(data)
      body.append(Data("\r\n".utf8))
    }
    part("name=\"meta\"", try JSONEncoder().encode(bundle.meta))
    part("name=\"bundle\"; filename=\"bundle.tar.gz\"\r\nContent-Type: application/gzip", bundle.archive)
    body.append(Data("--\(boundary)--\r\n".utf8))
    request.httpMethod = "POST"
    request.httpBody = body
    request.setValue("multipart/form-data; boundary=\(boundary)", forHTTPHeaderField: "Content-Type")
    return request
  }

  private func answer(to request: URLRequest) async -> (data: Data, status: Int)? {
    let config = URLSessionConfiguration.ephemeral
    config.timeoutIntervalForResource = timeout   // bound the entire upload, even if the peer keeps trickling bytes
    config.waitsForConnectivity = false
    config.httpCookieStorage = nil
    config.urlCredentialStorage = nil
    let session = URLSession(configuration: config, delegate: NoRedirect(), delegateQueue: nil)
    defer { session.finishTasksAndInvalidate() }
    guard let (data, response) = try? await session.data(for: request) else { return nil }
    return (data, (response as? HTTPURLResponse)?.statusCode ?? 0)
  }

  /// The server's answer about the group; nil when there is none.
  func community() async -> Data? {
    guard var request = try? Self.request(to: "v1/community", endpoint: endpoint) else { return nil }
    request.setValue("*", forHTTPHeaderField: "Accept-Language")   // not the user's languages
    guard let (data, status) = await answer(to: request), status == 200 else { return nil }
    return data
  }

  func send(_ bundle: PianoFeedbackBundle) async -> PianoFeedbackError? {
    guard let request = try? Self.request(bundle, endpoint: endpoint) else { return .notConfigured }
    guard let (data, status) = await answer(to: request) else { return .offline }
    // A hotel's login page also answers 200.
    guard status == 200, (try? JSONSerialization.jsonObject(with: data) as? [String: Any])?["ok"] as? Bool == true else {
      return status == 200 ? .offline : .refused(status)
    }
    return nil
  }
}
