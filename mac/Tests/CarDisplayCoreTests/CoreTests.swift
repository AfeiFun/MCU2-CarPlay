import CarDisplayCore
import CoreGraphics
import Foundation
import Testing

@Suite struct ProtocolTests {
    @Test func messagesMatchTheCarsLayout() {
        #expect(CarProtocol.message(.ping) == Data([0, 0, 0, 0, 7, 0, 0, 0]))
        // 前 4 字节魔数、版本 1、名字
        #expect(CarProtocol.hello(name: "M") == Data([7, 0, 0, 0, 1, 0, 0, 0, 0x54, 0x4D, 0x44, 0x50, 1, 0, 0x4D]))
        #expect(CarProtocol.videoConfig(width: 1920, height: 1200, avcC: Data([9]))
            == Data([7, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0x80, 0x07, 0xB0, 0x04, 9]))
        #expect(CarProtocol.videoFrame(sequence: 258, keyframe: true, nalus: Data([5]))
            == Data([5, 0, 0, 0, 3, 1, 0, 0, 2, 1, 0, 0, 5]))
        #expect(CarProtocol.audioStart(sampleRate: 48000, channels: 2)
            == Data([6, 0, 0, 0, 4, 0, 0, 0, 0x80, 0xBB, 0, 0, 2, 0]))
    }

    @Test func parserHandlesAnySplit() throws {
        var stream = CarProtocol.message(.frameShown, Data([1, 0, 0, 0]))
        stream.append(Data([2, 0, 0, 0, 0xEE, 0, 0, 0, 9, 9])) // 更新的车机才有的消息
        stream.append(CarProtocol.message(.bye, Data([1])))
        for step in 1...stream.count {
            var parser = MessageParser()
            var got: [(CarProtocol.Kind, Data)] = []
            var at = 0
            while at < stream.count {
                got += try parser.push(stream.subdata(in: at..<min(at + step, stream.count)))
                at += step
            }
            #expect(got.map(\.0) == [.frameShown, .bye])
            #expect(got.map(\.1) == [Data([1, 0, 0, 0]), Data([1])])
        }
        var parser = MessageParser()
        #expect(throws: MessageParser.Failure.self) { try parser.push(Data([255, 255, 255, 255, 1, 0, 0, 0])) }
    }

    @Test func welcomeRejectsNonsense() {
        func payload(_ v: [UInt16]) -> Data { v.reduce(into: Data()) { $0.append(le: $1) } }
        let w = Welcome(payload([1, 1920, 1200, 60, 330, 206]))
        #expect(w?.width == 1920 && w?.height == 1200 && w?.fps == 60 && w?.widthMM == 330)
        #expect(Welcome(payload([1, 0, 1200, 60, 330, 206])) == nil)
        #expect(Welcome(payload([1, 60000, 1200, 60, 330, 206])) == nil)
        #expect(Welcome(payload([1, 1920, 1200, 0, 330, 206])) == nil)
        #expect(Welcome(Data([1, 0])) == nil)
    }

    @Test func touches() {
        #expect(Touch.parse(Data([1, 0, 1, 0, 0, 255, 255])) == [Touch(down: true, x: 0, y: 1)])
        #expect(Touch.parse(Data([0])) == [])
        #expect(Touch.parse(Data([2, 0, 1, 0, 0, 0, 0])) == nil)
        #expect(Touch.parse(Data()) == nil)
    }
}

@Suite struct FlowWindowTests {
    @Test func limitsFramesUnderWay() {
        var w = FlowWindow(limits: 2 ... 2)
        let a = w.begin(at: 0), b = w.begin(at: 0.01)
        #expect(!w.isOpen)
        w.shown(a, at: 0.02)
        #expect(w.isOpen && w.inFlight == 1 && abs(w.latency! - 0.02) < 1e-9)
        w.abandon(b)
        #expect(w.inFlight == 0)
        w.shown(99, at: 1) // 不认识的确认
        let c = w.begin(at: 1), d = w.begin(at: 1)
        w.shown(d, at: 1.01) // c 的确认丢了
        #expect(w.inFlight == 0)
        #expect(c != d)
    }

    @Test func recoversWhenTheCarStopsAnswering() {
        var w = FlowWindow(limits: 1 ... 1)
        let idle = w.recoverIfStalled(at: 100)
        _ = w.begin(at: 0)
        let early = w.recoverIfStalled(at: 0.9)
        let late = w.recoverIfStalled(at: 1.1)
        #expect(!idle && !early && late)
        #expect(w.isOpen)
    }

    @Test func slowLinesGetMoreFramesUnderWay() {
        var w = FlowWindow(limits: 6 ... 30, stallTimeout: 2)
        #expect(w.limit == 6)
        w.shown(w.begin(at: 0), at: 0.5)
        #expect(w.limit == 22)
        w.shown(w.begin(at: 1), at: 3) // 排队变慢不会让上限变大
        #expect(w.limit == 22)
        _ = w.begin(at: 10)
        let early = w.recoverIfStalled(at: 12.9), late = w.recoverIfStalled(at: 13.1)
        #expect(!early && late)
        w.shown(w.begin(at: 20), at: 20.01)
        #expect(w.limit == 6)
    }
}

@Suite struct TouchGestureTests {
    let size = CGSize(width: 1920, height: 1200)
    func finger(_ x: Double, _ y: Double, down: Bool = true) -> Touch { Touch(down: down, x: x / 1920, y: y / 1200) }
    func at(_ x: Double, _ y: Double) -> CGPoint { CGPoint(x: x / 1920 * 1920, y: y / 1200 * 1200) }

    @Test func tapAndDoubleTap() {
        var g = TouchGestures(size: size)
        let r1 = g.update([finger(960, 600)], at: 0)
        #expect(r1 == [.move(at(960, 600))])
        let r2 = g.update([finger(963, 600)], at: 0.05)
        #expect(r2 == []) // 手抖
        let r3 = g.update([finger(963, 600, down: false)], at: 0.1)
        #expect(r3
            == [.press(at(960, 600), clicks: 1), .release(at(960, 600), clicks: 1)])
        _ = g.update([finger(960, 600)], at: 0.2)
        let r4 = g.update([finger(960, 600, down: false)], at: 0.3)
        #expect(r4
            == [.press(at(960, 600), clicks: 2), .release(at(960, 600), clicks: 2)])
        _ = g.update([finger(960, 600)], at: 1.5)
        let r5 = g.update([finger(960, 600, down: false)], at: 1.6)
        #expect(r5.first == .press(at(960, 600), clicks: 1))
    }

    @Test func dragStartsWhereTheFingerLanded() {
        var g = TouchGestures(size: size)
        _ = g.update([finger(480, 300)], at: 0)
        let r6 = g.update([finger(960, 300)], at: 0.1)
        #expect(r6 == [.press(at(480, 300), clicks: 1), .drag(at(960, 300))])
        let r7 = g.update([finger(960, 600)], at: 2)
        #expect(r7 == [.drag(at(960, 600))])
        let r8 = g.tick(at: 5)
        #expect(r8 == []) // 拖着不动不是长按
        let r9 = g.update([finger(960, 600, down: false)], at: 5)
        #expect(r9 == [.release(at(960, 600), clicks: 1)])
    }

    @Test func longPressIsARightClickOnce() {
        var g = TouchGestures(size: size)
        _ = g.update([finger(480, 300)], at: 0)
        let r10 = g.tick(at: 0.5)
        #expect(r10 == [])
        let r11 = g.tick(at: 0.61)
        #expect(r11 == [.rightClick(at(480, 300))])
        let r12 = g.tick(at: 0.7)
        #expect(r12 == [])
        let r13 = g.update([finger(480, 300, down: false)], at: 0.8)
        #expect(r13 == [])
        let r14 = g.update([finger(480, 300)], at: 1)
        #expect(r14 == [.move(at(480, 300))]) // 可以重新开始
    }

    @Test func twoFingersScroll() {
        var g = TouchGestures(size: size)
        _ = g.update([finger(480, 300)], at: 0)
        let r15 = g.update([finger(480, 300), finger(960, 300)], at: 0.02)
        #expect(r15 == [])
        let moved = g.update([finger(480, 600), finger(960, 600)], at: 0.1)
        #expect(moved == [.scroll(dx: 0, dy: 300)])
        // 先抬起一根手指，不能变成点击或拖拽
        let r16 = g.update([finger(480, 600), finger(960, 600, down: false)], at: 0.2)
        #expect(r16 == [])
        let r17 = g.update([finger(100, 100)], at: 0.3)
        #expect(r17 == [])
        let r18 = g.update([finger(100, 100, down: false)], at: 0.4)
        #expect(r18 == [])
    }

    @Test func cancelReleasesTheButton() {
        var g = TouchGestures(size: size)
        _ = g.update([finger(480, 300)], at: 0)
        let r19 = g.update([], at: 0.1)
        #expect(r19 == [])
        _ = g.update([finger(480, 300)], at: 1)
        _ = g.update([finger(960, 300)], at: 1.1)
        let r20 = g.update([], at: 1.2)
        #expect(r20 == [.release(at(960, 300), clicks: 1)])
        let r21 = g.cancel()
        #expect(r21 == [])
    }

    @Test func staysOnTheDisplay() {
        var g = TouchGestures(size: size)
        let r22 = g.update([Touch(down: true, x: 1, y: 1)], at: 0)
        #expect(r22 == [.move(CGPoint(x: 1919, y: 1199))])
    }
}
