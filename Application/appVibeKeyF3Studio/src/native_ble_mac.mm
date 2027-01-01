/* native_ble_mac.mm — macOS BLE worker 原生实现（CoreBluetooth / Objective-C++，Phase 2b）
 * 取代 ble_status_worker_mac.py (ble-led) 与 ble_config_worker_mac.py (ble-config)。
 * ⚠️ 需在 macOS 14+ 构建并做真机回归（Windows 开发机无法编译本文件）。 */

#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>

#include "native_ble.h"
#include "native_config_core.h"
#include "native_worker_io.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QProcess>
#include <QString>
#include <QStringList>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

using namespace native_io;

namespace {

const char *kUuidLedSvc   = "0000ff00-0000-1000-8000-00805f9b34fb";
const char *kUuidLedChar  = "0000ff01-0000-1000-8000-00805f9b34fb";
const char *kUuidCfgChar  = "0000ff03-0000-1000-8000-00805f9b34fb";
const char *kUuidRspChar  = "0000ff04-0000-1000-8000-00805f9b34fb";
const char *kUuidHidSvc   = "00001812-0000-1000-8000-00805f9b34fb";
const char *kUuidDisSvc   = "0000180a-0000-1000-8000-00805f9b34fb";
const char *kUuidBattSvc  = "0000180f-0000-1000-8000-00805f9b34fb";
const char *kUuidBattChar = "00002a19-0000-1000-8000-00805f9b34fb";

const int kCfgReadLenOld = 40;
const int kCfgReadLenNew = 348;   /* 12-20: sizeof(key_config_storage_t) 332->348 */
const double kReplyTimeout = 6.0;
const double kInfoTimeout = 4.0;

// 规范化 UUID 为 32 位小写 hex（无连字符）；16/32 位短 UUID 先展开为 SIG base 128-bit
std::string normUuidString(NSString *us)
{
    if (!us || us.length == 0)
        return std::string();
    std::string s(us.UTF8String);
    for (char &c : s)
        c = char(tolower(static_cast<unsigned char>(c)));
    for (char &c : s) {
        if (c == '-')
            c = '\0';
    }
    std::string out;
    out.reserve(32);
    for (char c : s) {
        if (c != '\0')
            out.push_back(c);
    }
    if (out.size() == 4)
        out = "0000" + out + "00001000800000805f9b34fb";
    else if (out.size() == 8)
        out = out + "00001000800000805f9b34fb";
    return out;
}

std::string normUuid(CBUUID *u)
{
    if (!u)
        return std::string();
    return normUuidString(u.UUIDString);
}

CBUUID *cbUuid(const char *s)
{
    return [CBUUID UUIDWithString:[NSString stringWithUTF8String:s]];
}

void mactrace(const QString &msg)
{
    err(QStringLiteral("[ble-mac] ") + msg);
}

void sleepMs(int ms)
{
    if (ms > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

struct BleSync {
    std::mutex mu;
    std::condition_variable cv;

    int state = 0;               // CBManagerState
    bool stateKnown = false;

    std::string opKey;           // 当前操作目标 peripheral 的 identifier.UUIDString
    bool connectDone = false;
    bool connectOk = false;
    std::string connectErr;

    bool svcDone = false;
    bool svcOk = false;

    bool charDone = false;
    bool charOk = false;

    bool notifyDone = false;
    bool notifyOk = false;
    std::string notifyUuid;

    bool readDone = false;
    bool readOk = false;

    bool writeDone = false;
    bool writeOk = false;
    std::string writeUuid;

    NSMutableData *notifyData = nil;

    bool peerDisconnected = false;

    NSMutableArray *scanList = nil;
    NSMutableDictionary *scanNames = nil;
    NSMutableDictionary *scanRssi = nil;
    NSMutableDictionary *scanUuids = nil;
};

} // namespace

@interface VKBleCentral : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate> {
    CBCentralManager *_central;
    dispatch_queue_t _queue;
    BleSync *_sync;
    NSMutableDictionary<NSString *, CBPeripheral *> *_held;
    CBPeripheral *_active;
    NSArray<CBService *> *_lastServices;
    NSArray<CBCharacteristic *> *_lastChars;
    NSData *_lastReadValue;
    CBCharacteristic *_notifyChar;
    CBCharacteristic *_readChar;
    CBCharacteristic *_writeChar;
}
- (instancetype)init;
- (int)stateCached;
- (int)waitForStateKnown:(NSTimeInterval)timeout;
- (NSArray<CBPeripheral *> *)retrieveWithServices:(NSArray<CBUUID *> *)svcs;
- (NSArray<NSDictionary *> *)scanForDuration:(NSTimeInterval)duration;
- (BOOL)connectPeripheral:(CBPeripheral *)p timeout:(NSTimeInterval)sec;
- (BOOL)discoverServicesFor:(CBPeripheral *)p
                   services:(NSArray<CBUUID *> *)svcs
                    timeout:(NSTimeInterval)sec
                     result:(NSArray<CBService *> * __autoreleasing *)outSvcs;
- (BOOL)discoverCharacteristicsFor:(CBPeripheral *)p
                            service:(CBService *)svc
                            timeout:(NSTimeInterval)sec
                             result:(NSArray<CBCharacteristic *> * __autoreleasing *)outChars;
- (BOOL)setNotify:(BOOL)enable
       peripheral:(CBPeripheral *)p
   characteristic:(CBCharacteristic *)ch
          timeout:(NSTimeInterval)sec;
- (BOOL)readCharacteristic:(CBPeripheral *)p
            characteristic:(CBCharacteristic *)ch
                   timeout:(NSTimeInterval)sec
                     value:(NSData * __autoreleasing *)outVal;
- (BOOL)writeData:(NSData *)data
       peripheral:(CBPeripheral *)p
   characteristic:(CBCharacteristic *)ch
     withResponse:(BOOL)resp
          timeout:(NSTimeInterval)sec;
- (void)clearNotify;
- (NSData *)notifySnapshot;
- (NSUInteger)notifyLength;
- (BOOL)isConnected:(CBPeripheral *)p;
- (BOOL)peerDisconnected;
- (void)resetPeerDisconnected;
- (void)disconnectPeripheral:(CBPeripheral *)p;
@end

@implementation VKBleCentral

- (instancetype)init
{
    self = [super init];
    if (self) {
        _sync = new BleSync();
        _sync->scanList = [NSMutableArray array];
        _sync->scanNames = [NSMutableDictionary dictionary];
        _sync->scanRssi = [NSMutableDictionary dictionary];
        _sync->scanUuids = [NSMutableDictionary dictionary];
        _sync->notifyData = [NSMutableData data];
        _held = [NSMutableDictionary dictionary];
        _queue = dispatch_queue_create("com.vibekey.ble", DISPATCH_QUEUE_SERIAL);
        _central = [[CBCentralManager alloc] initWithDelegate:self
                                                       queue:_queue
                                                     options:@{CBCentralManagerOptionShowPowerAlertKey: @NO}];
    }
    return self;
}

- (void)dealloc
{
    if (_central) {
        _central.delegate = nil;
        [_central stopScan];
        _central = nil;
    }
    delete _sync;
    _sync = nullptr;
}

- (int)stateCached
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    return _sync->state;
}

- (int)waitForStateKnown:(NSTimeInterval)timeout
{
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(timeout * 1000.0)),
                       [this]() { return _sync->stateKnown; });
    return _sync->state;
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)central
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    _sync->state = (int)central.state;
    _sync->stateKnown = YES;
    _sync->cv.notify_all();
}

- (NSArray<CBPeripheral *> *)retrieveWithServices:(NSArray<CBUUID *> *)svcs
{
    if (!_central)
        return @[];
    if ([self stateCached] != CBManagerStatePoweredOn)
        return @[];
    @try {
        NSArray<CBPeripheral *> *r = [_central retrieveConnectedPeripheralsWithServices:svcs];
        return r ?: @[];
    } @catch (NSException *e) {
        return @[];
    }
}

- (void)centralManager:(CBCentralManager *)central
 didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *, id> *)advertisementData
                  RSSI:(NSNumber *)RSSI
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    if (!_sync->scanList)
        return;
    NSString *key = peripheral.identifier.UUIDString;
    BOOL exists = NO;
    for (CBPeripheral *p in _sync->scanList) {
        if ([p.identifier isEqual:peripheral.identifier]) {
            exists = YES;
            break;
        }
    }
    if (!exists)
        [_sync->scanList addObject:peripheral];
    NSString *nm = peripheral.name;
    if (nm.length == 0) {
        id advName = advertisementData[CBAdvertisementDataLocalNameKey];
        if ([advName isKindOfClass:[NSString class]])
            nm = (NSString *)advName;
    }
    if (nm.length > 0)
        _sync->scanNames[key] = nm;
    _sync->scanRssi[key] = RSSI ?: @(-127);
    NSMutableArray<NSString *> *us = [NSMutableArray array];
    id svcObj = advertisementData[CBAdvertisementDataServiceUUIDsKey];
    if ([svcObj isKindOfClass:[NSArray class]]) {
        for (CBUUID *u in (NSArray *)svcObj) {
            if ([u isKindOfClass:[CBUUID class]]) {
                std::string n = normUuid(u);
                [us addObject:[NSString stringWithUTF8String:n.c_str()]];
            }
        }
    }
    id ovObj = advertisementData[CBAdvertisementDataOverflowServiceUUIDsKey];
    if ([ovObj isKindOfClass:[NSArray class]]) {
        for (CBUUID *u in (NSArray *)ovObj) {
            if ([u isKindOfClass:[CBUUID class]]) {
                std::string n = normUuid(u);
                [us addObject:[NSString stringWithUTF8String:n.c_str()]];
            }
        }
    }
    _sync->scanUuids[key] = us;
    _sync->cv.notify_all();
}

- (NSArray<NSDictionary *> *)scanForDuration:(NSTimeInterval)duration
{
    if ([self stateCached] != CBManagerStatePoweredOn)
        return @[];
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->scanList = [NSMutableArray array];
        _sync->scanNames = [NSMutableDictionary dictionary];
        _sync->scanRssi = [NSMutableDictionary dictionary];
        _sync->scanUuids = [NSMutableDictionary dictionary];
    }
    [_central scanForPeripheralsWithServices:nil
                                    options:@{CBCentralManagerScanOptionAllowDuplicatesKey: @NO}];
    sleepMs(int(duration * 1000.0));
    [_central stopScan];

    std::lock_guard<std::mutex> lk(_sync->mu);
    NSMutableArray *out = [NSMutableArray array];
    for (CBPeripheral *p in _sync->scanList) {
        NSString *key = p.identifier.UUIDString;
        NSDictionary *d = @{
            @"p": p,
            @"name": _sync->scanNames[key] ?: @"",
            @"rssi": _sync->scanRssi[key] ?: @(-127),
            @"uuids": _sync->scanUuids[key] ?: @[],
        };
        [out addObject:d];
    }
    return out;
}

- (BOOL)connectPeripheral:(CBPeripheral *)p timeout:(NSTimeInterval)sec
{
    if (!p)
        return NO;
    if ([self stateCached] != CBManagerStatePoweredOn)
        return NO;
    NSString *key = p.identifier.UUIDString;
    _held[key] = p;
    _active = p;
    p.delegate = self;
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->opKey = std::string(key.UTF8String);
        _sync->connectDone = NO;
        _sync->connectOk = NO;
        _sync->connectErr.clear();
        _sync->peerDisconnected = NO;
    }
    if (p.state == CBPeripheralStateConnected)
        return YES;
    [_central connectPeripheral:p options:nil];
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(sec * 1000.0)),
                       [this]() { return _sync->connectDone; });
    if (!_sync->connectDone) {
        lk.unlock();
        [_central cancelPeripheralConnection:p];
        return NO;
    }
    return _sync->connectOk ? YES : NO;
}

- (void)centralManager:(CBCentralManager *)central didConnectPeripheral:(CBPeripheral *)peripheral
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    std::string k(peripheral.identifier.UUIDString.UTF8String);
    if (k == _sync->opKey) {
        _sync->connectDone = YES;
        _sync->connectOk = YES;
    }
    _sync->cv.notify_all();
}

- (void)centralManager:(CBCentralManager *)central
 didFailToConnectPeripheral:(CBPeripheral *)peripheral
                  error:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    std::string k(peripheral.identifier.UUIDString.UTF8String);
    if (k == _sync->opKey) {
        _sync->connectDone = YES;
        _sync->connectOk = NO;
        _sync->connectErr = std::string(error.localizedDescription.UTF8String ?: "failed");
    }
    _sync->cv.notify_all();
}

- (void)centralManager:(CBCentralManager *)central
 didDisconnectPeripheral:(CBPeripheral *)peripheral
                  error:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    _sync->peerDisconnected = YES;
    _sync->cv.notify_all();
}

- (BOOL)discoverServicesFor:(CBPeripheral *)p
                   services:(NSArray<CBUUID *> *)svcs
                    timeout:(NSTimeInterval)sec
                     result:(NSArray<CBService *> * __autoreleasing *)outSvcs
{
    if (!p)
        return NO;
    NSString *key = p.identifier.UUIDString;
    p.delegate = self;
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->opKey = std::string(key.UTF8String);
        _sync->svcDone = NO;
        _sync->svcOk = NO;
    }
    _lastServices = nil;
    [p discoverServices:svcs];
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(sec * 1000.0)),
                       [this]() { return _sync->svcDone; });
    if (!_sync->svcDone)
        return NO;
    if (outSvcs)
        *outSvcs = _lastServices;
    return _sync->svcOk ? YES : NO;
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    std::string k(peripheral.identifier.UUIDString.UTF8String);
    if (k != _sync->opKey)
        return;
    _lastServices = peripheral.services;
    _sync->svcOk = (error == nil);
    _sync->svcDone = YES;
    _sync->cv.notify_all();
}

- (BOOL)discoverCharacteristicsFor:(CBPeripheral *)p
                            service:(CBService *)svc
                            timeout:(NSTimeInterval)sec
                             result:(NSArray<CBCharacteristic *> * __autoreleasing *)outChars
{
    if (!p || !svc)
        return NO;
    NSString *key = p.identifier.UUIDString;
    p.delegate = self;
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->opKey = std::string(key.UTF8String);
        _sync->charDone = NO;
        _sync->charOk = NO;
    }
    _lastChars = nil;
    [p discoverCharacteristics:nil forService:svc];
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(sec * 1000.0)),
                       [this]() { return _sync->charDone; });
    if (!_sync->charDone)
        return NO;
    if (outChars)
        *outChars = _lastChars;
    return _sync->charOk ? YES : NO;
}

- (void)peripheral:(CBPeripheral *)peripheral
 didDiscoverCharacteristicsForService:(CBService *)service
                              error:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    std::string k(peripheral.identifier.UUIDString.UTF8String);
    if (k != _sync->opKey)
        return;
    _lastChars = service.characteristics;
    _sync->charOk = (error == nil);
    _sync->charDone = YES;
    _sync->cv.notify_all();
}

- (BOOL)setNotify:(BOOL)enable
       peripheral:(CBPeripheral *)p
   characteristic:(CBCharacteristic *)ch
          timeout:(NSTimeInterval)sec
{
    if (!p || !ch)
        return NO;
    NSString *key = p.identifier.UUIDString;
    p.delegate = self;
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->opKey = std::string(key.UTF8String);
        _sync->notifyUuid = enable ? normUuid(ch.UUID) : std::string();
        _sync->notifyDone = NO;
        _sync->notifyOk = NO;
        if (enable)
            _sync->notifyData = [NSMutableData data];
    }
    _notifyChar = enable ? ch : nil;
    [p setNotifyValue:enable forCharacteristic:ch];
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(sec * 1000.0)),
                       [this]() { return _sync->notifyDone; });
    return (_sync->notifyDone && _sync->notifyOk) ? YES : NO;
}

- (void)peripheral:(CBPeripheral *)peripheral
 didUpdateNotificationStateForCharacteristic:(CBCharacteristic *)characteristic
                                      error:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    std::string k(peripheral.identifier.UUIDString.UTF8String);
    if (k != _sync->opKey)
        return;
    if (normUuid(characteristic.UUID) != _sync->notifyUuid)
        return;
    _sync->notifyOk = (error == nil);
    _sync->notifyDone = YES;
    _sync->cv.notify_all();
}

- (void)peripheral:(CBPeripheral *)peripheral
 didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
                           error:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    if (!_sync->notifyUuid.empty() && normUuid(characteristic.UUID) == _sync->notifyUuid) {
        if (characteristic.value)
            [_sync->notifyData appendData:characteristic.value];
        _sync->cv.notify_all();
    }
    if (_readChar && characteristic == _readChar) {
        _lastReadValue = characteristic.value;
        _sync->readOk = (error == nil);
        _sync->readDone = YES;
        _sync->cv.notify_all();
    }
}

- (BOOL)readCharacteristic:(CBPeripheral *)p
            characteristic:(CBCharacteristic *)ch
                   timeout:(NSTimeInterval)sec
                     value:(NSData * __autoreleasing *)outVal
{
    if (!p || !ch)
        return NO;
    NSString *key = p.identifier.UUIDString;
    p.delegate = self;
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->opKey = std::string(key.UTF8String);
        _sync->readDone = NO;
        _sync->readOk = NO;
    }
    _lastReadValue = nil;
    _readChar = ch;
    [p readValueForCharacteristic:ch];
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(sec * 1000.0)),
                       [this]() { return _sync->readDone; });
    if (!_sync->readDone)
        return NO;
    if (outVal)
        *outVal = _lastReadValue;
    return _sync->readOk ? YES : NO;
}

- (BOOL)writeData:(NSData *)data
       peripheral:(CBPeripheral *)p
   characteristic:(CBCharacteristic *)ch
     withResponse:(BOOL)resp
          timeout:(NSTimeInterval)sec
{
    if (!p || !ch)
        return NO;
    if (p.state != CBPeripheralStateConnected)
        return NO;
    if (!resp) {
        [p writeValue:data forCharacteristic:ch type:CBCharacteristicWriteWithoutResponse];
        return YES;
    }
    NSString *key = p.identifier.UUIDString;
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->opKey = std::string(key.UTF8String);
        _sync->writeUuid = normUuid(ch.UUID);
        _sync->writeDone = NO;
        _sync->writeOk = NO;
    }
    _writeChar = ch;
    [p writeValue:data forCharacteristic:ch type:CBCharacteristicWriteWithResponse];
    std::unique_lock<std::mutex> lk(_sync->mu);
    _sync->cv.wait_for(lk,
                       std::chrono::milliseconds((long long)(sec * 1000.0)),
                       [this]() { return _sync->writeDone; });
    return (_sync->writeDone && _sync->writeOk) ? YES : NO;
}

- (void)peripheral:(CBPeripheral *)peripheral
 didWriteValueForCharacteristic:(CBCharacteristic *)characteristic
                          error:(NSError *)error
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    std::string k(peripheral.identifier.UUIDString.UTF8String);
    if (k != _sync->opKey)
        return;
    if (normUuid(characteristic.UUID) != _sync->writeUuid)
        return;
    _sync->writeOk = (error == nil);
    _sync->writeDone = YES;
    _sync->cv.notify_all();
}

- (void)clearNotify
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    _sync->notifyData = [NSMutableData data];
}

- (NSData *)notifySnapshot
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    return [_sync->notifyData copy] ?: [NSData data];
}

- (NSUInteger)notifyLength
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    return _sync->notifyData.length;
}

- (BOOL)isConnected:(CBPeripheral *)p
{
    return (p && p.state == CBPeripheralStateConnected) ? YES : NO;
}

- (BOOL)peerDisconnected
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    return _sync->peerDisconnected ? YES : NO;
}

- (void)resetPeerDisconnected
{
    std::lock_guard<std::mutex> lk(_sync->mu);
    _sync->peerDisconnected = NO;
}

- (void)disconnectPeripheral:(CBPeripheral *)p
{
    if (!p)
        return;
    NSString *key = p.identifier.UUIDString;
    const BOOL needCancel = (p.state != CBPeripheralStateDisconnected);
    {
        std::lock_guard<std::mutex> lk(_sync->mu);
        _sync->notifyUuid.clear();
        _sync->peerDisconnected = NO;
    }
    if (needCancel) {
        [_central cancelPeripheralConnection:p];
        std::unique_lock<std::mutex> lk(_sync->mu);
        _sync->cv.wait_for(lk,
                           std::chrono::milliseconds(2000),
                           [this]() { return _sync->peerDisconnected; });
    }
    _notifyChar = nil;
    _readChar = nil;
    _writeChar = nil;
    if (_active == p)
        _active = nil;
    [_held removeObjectForKey:key];
}

@end

namespace {

const std::string kLedSvcKey   = normUuidString(@"0000ff00-0000-1000-8000-00805f9b34fb");
const std::string kLedCharKey  = normUuidString(@"0000ff01-0000-1000-8000-00805f9b34fb");
const std::string kCfgCharKey  = normUuidString(@"0000ff03-0000-1000-8000-00805f9b34fb");
const std::string kRspCharKey  = normUuidString(@"0000ff04-0000-1000-8000-00805f9b34fb");
const std::string kHidSvcKey   = normUuidString(@"00001812-0000-1000-8000-00805f9b34fb");
const std::string kDisSvcKey   = normUuidString(@"0000180a-0000-1000-8000-00805f9b34fb");
const std::string kBattSvcKey  = normUuidString(@"0000180f-0000-1000-8000-00805f9b34fb");
const std::string kBattCharKey = normUuidString(@"00002a19-0000-1000-8000-00805f9b34fb");

QString qs(NSString *s)
{
    return s ? QString::fromNSString(s) : QString();
}

int btAuth()
{
    return (int)[CBManager authorization];
}

/* 等待用户在系统蓝牙授权弹窗里做出选择（轮询授权状态本身不弹窗）。
 * 返回 true=已授权。 */
bool awaitAuthorization(double budgetSec)
{
    const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds((long long)(budgetSec * 1000.0));
    bool logged = false;
    while (std::chrono::steady_clock::now() < deadline) {
        const int a = btAuth();
        if (a == 3) {
            mactrace(QStringLiteral("用户已授予蓝牙权限"));
            return true;
        }
        if (a == 1 || a == 2) {
            mactrace(QStringLiteral("用户拒绝蓝牙权限 (authorization=%1)").arg(a));
            return false;
        }
        if (!logged) {
            mactrace(QStringLiteral("蓝牙授权未决：系统弹窗已出现，等待用户选择 ..."));
            logged = true;
        }
        sleepMs(500);
    }
    mactrace(QStringLiteral("等待蓝牙授权超时 (%1s)").arg(int(budgetSec)));
    return false;
}

/* 系统"已连接"外设候选：先查 HID/设备信息服务（系统按 HID 连上 VibeKey，
 * 只查 0xFF00 在 macOS 上经常返回 0 个），再补一次 0xFF00，按 identifier 去重。 */
NSArray<CBPeripheral *> *retrieveCandidates(VKBleCentral *c, bool logEach)
{
    NSMutableArray<CBPeripheral *> *out = [NSMutableArray array];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSArray<NSArray<CBUUID *> *> *groups = @[
        @[cbUuid(kUuidHidSvc), cbUuid(kUuidDisSvc)],
        @[cbUuid(kUuidLedSvc)],
    ];
    for (NSArray<CBUUID *> *g in groups) {
        NSArray<CBPeripheral *> *devs = [c retrieveWithServices:g];
        for (CBPeripheral *p in devs) {
            NSString *key = p.identifier.UUIDString;
            if ([seen containsObject:key])
                continue;
            [seen addObject:key];
            [out addObject:p];
            if (logEach) {
                const QString nm = (p.name.length > 0) ? qs(p.name) : QStringLiteral("(no name)");
                mactrace(QStringLiteral("connected candidate: %1 %2").arg(qs(key), nm));
            }
        }
    }
    return out;
}

/* 连上去看有没有 0xFF00 服务：1=有 0=无 -1=连接/发现失败(结论未知) */
int hasLedService(VKBleCentral *c, CBPeripheral *p, double connectTimeout)
{
    if (![c connectPeripheral:p timeout:connectTimeout])
        return -1;
    int result = -1;
    NSArray<CBService *> *svcs = nil;
    if ([c discoverServicesFor:p
                      services:@[cbUuid(kUuidLedSvc)]
                       timeout:8.0
                        result:&svcs]) {
        result = 0;
        for (CBService *s in svcs) {
            if (normUuid(s.UUID) == kLedSvcKey) {
                result = 1;
                break;
            }
        }
    }
    [c disconnectPeripheral:p];
    return result;
}

int readBattery(VKBleCentral *c, CBPeripheral *p, double connectTimeout)
{
    if (![c connectPeripheral:p timeout:connectTimeout])
        return -1;
    int batt = -1;
    NSArray<CBService *> *svcs = nil;
    if ([c discoverServicesFor:p
                      services:@[cbUuid(kUuidBattSvc)]
                       timeout:10.0
                        result:&svcs]) {
        for (CBService *s in svcs) {
            if (normUuid(s.UUID) != kBattSvcKey)
                continue;
            NSArray<CBCharacteristic *> *chars = nil;
            if ([c discoverCharacteristicsFor:p service:s timeout:8.0 result:&chars]) {
                for (CBCharacteristic *ch in chars) {
                    if (normUuid(ch.UUID) != kBattCharKey)
                        continue;
                    NSData *val = nil;
                    if ([c readCharacteristic:p characteristic:ch timeout:6.0 value:&val] && val.length >= 1) {
                        const uint8_t v = ((const uint8_t *)val.bytes)[0];
                        if (v <= 100)
                            batt = (int)v;
                    }
                    break;
                }
            }
            break;
        }
    }
    [c disconnectPeripheral:p];
    return batt;
}

QString identityCachePath()
{
    return QDir::tempPath() + QStringLiteral("/vibekey-ble-identity.json");
}

QJsonObject identityLoad()
{
    QFile f(identityCachePath());
    if (!f.open(QIODevice::ReadOnly))
        return QJsonObject();
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject())
        return QJsonObject();
    return doc.object();
}

void identitySave(const QJsonObject &cache)
{
    QFile f(identityCachePath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    f.write(QJsonDocument(cache).toJson(QJsonDocument::Compact));
}

/* ble_status_worker_mac._pick_vibekey：名字命中 -> 身份缓存 -> (允许时)GATT 验证 */
CBPeripheral *pickVibekeyStatus(VKBleCentral *c, NSArray<CBPeripheral *> *devs, bool allowProbe)
{
    if (!devs || devs.count == 0)
        return nil;
    for (CBPeripheral *d in devs) {
        if (qs(d.name).toLower().contains(QStringLiteral("vibekey")))
            return d;
    }
    QJsonObject cache = identityLoad();
    NSMutableArray<CBPeripheral *> *unknown = [NSMutableArray array];
    for (CBPeripheral *d in devs) {
        const QString addr = qs(d.identifier.UUIDString).toUpper();
        if (cache.contains(addr)) {
            if (cache.value(addr).toBool()) {
                mactrace(QStringLiteral("identity cache hit: %1 = VibeKey").arg(addr));
                return d;
            }
            continue;
        }
        [unknown addObject:d];
    }
    if (!allowProbe) {
        mactrace(QStringLiteral("%1 unnamed connected device(s) need identity probe (skipped in fast status path)")
                     .arg((int)unknown.count));
        return nil;
    }
    const int n = (int)((unknown.count < 3) ? unknown.count : 3);
    for (int i = 0; i < n; ++i) {
        CBPeripheral *d = unknown[(NSUInteger)i];
        const int ok = hasLedService(c, d, 10.0);
        if (ok < 0)
            continue;
        const QString addr = qs(d.identifier.UUIDString).toUpper();
        if (!addr.isEmpty()) {
            cache[addr] = (ok == 1);
            identitySave(cache);
        }
        if (ok == 1) {
            mactrace(QStringLiteral("identity verified by GATT: %1").arg(addr));
            return d;
        }
    }
    return nil;
}

/* 1=找到(devOut) 0=没有 -1=权限被拒 */
int connectedDeviceForStatus(VKBleCentral *c, bool allowProbe, CBPeripheral * __strong *devOut)
{
    if (devOut)
        *devOut = nil;
    const int st = [c waitForStateKnown:6.0];
    if (st == CBManagerStateUnauthorized)
        return -1;
    if (st != CBManagerStatePoweredOn) {
        const int a = btAuth();
        if (a == 1 || a == 2)
            return -1;
        mactrace(QStringLiteral("get_connected_devices hard-timeout (蓝牙关闭或未授权?)"));
        return 0;
    }
    NSArray<CBPeripheral *> *cands = retrieveCandidates(c, false);
    CBPeripheral *pick = pickVibekeyStatus(c, cands, allowProbe);
    if (pick) {
        if (devOut)
            *devOut = pick;
        return 1;
    }
    return 0;
}

struct SysBtInfo {
    int power = -1;              // -1 未知, 0 关, 1 开
    QStringList connected;       // 系统已连接设备名称
    QStringList paired;          // 系统已配对未连接设备名称
    QStringList pairedAddrs;     // 配对表里 VibeKey 条目的 device_address（大写）
};

/* system_profiler 读取系统蓝牙开关与配对表（不受本 App 的 TCC 限制）。 */
SysBtInfo systemBtState()
{
    SysBtInfo r;
    QProcess p;
    p.start(QStringLiteral("system_profiler"),
            QStringList() << QStringLiteral("SPBluetoothDataType") << QStringLiteral("-json"));
    if (!p.waitForFinished(5000)) {
        p.kill();
        p.waitForFinished(500);
        mactrace(QStringLiteral("system_profiler 失败: timeout"));
        return r;
    }
    const QByteArray raw = p.readAllStandardOutput();
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        mactrace(QStringLiteral("system_profiler 失败: 输出解析失败"));
        return r;
    }
    const QJsonArray arr = doc.object().value(QStringLiteral("SPBluetoothDataType")).toArray();
    if (arr.isEmpty())
        return r;
    const QJsonObject top = arr.at(0).toObject();
    const QJsonObject cp = top.value(QStringLiteral("controller_properties")).toObject();
    const QString state = cp.value(QStringLiteral("controller_state")).toString();
    if (!state.isEmpty())
        r.power = (state == QLatin1String("attrib_on")) ? 1 : 0;

    const QJsonArray conn = top.value(QStringLiteral("device_connected")).toArray();
    for (const QJsonValue &v : conn) {
        const QJsonObject item = v.toObject();
        for (auto it = item.constBegin(); it != item.constEnd(); ++it)
            r.connected.append(it.key());
    }
    const QJsonArray paired = top.value(QStringLiteral("device_not_connected")).toArray();
    for (const QJsonValue &v : paired) {
        const QJsonObject item = v.toObject();
        for (auto it = item.constBegin(); it != item.constEnd(); ++it) {
            const QString name = it.key();
            r.paired.append(name);
            if (name.toLower().contains(QStringLiteral("vibekey"))) {
                const QString addr = it.value().toObject().value(QStringLiteral("device_address"))
                        .toString().toUpper();
                if (!addr.isEmpty() && !r.pairedAddrs.contains(addr))
                    r.pairedAddrs.append(addr);
            }
        }
    }
    return r;
}

bool hasVibeKeyName(const QStringList &names)
{
    for (const QString &n : names) {
        if (n.toLower().contains(QStringLiteral("vibekey")))
            return true;
    }
    return false;
}

int macStatus()
{
    const int auth = btAuth();
    if (auth == 1 || auth == 2) {
        out(QStringLiteral("NOPERM"));
        mactrace(QStringLiteral("蓝牙权限已被拒绝 (authorization=%1)").arg(auth));
        return 0;
    }
    const bool pending = (auth != 3);
    if (pending)
        mactrace(QStringLiteral("蓝牙授权未决 (authorization=%1)").arg(auth));

    VKBleCentral *c = [[VKBleCentral alloc] init];
    CBPeripheral *dev = nil;
    int r = connectedDeviceForStatus(c, false, &dev);
    if (r < 0) {
        if (pending && awaitAuthorization(90.0)) {
            r = connectedDeviceForStatus(c, false, &dev);
            if (r <= 0) {
                out(QStringLiteral("NOPERM"));
                mactrace(QStringLiteral("授权后重试失败"));
                return 0;
            }
        } else {
            out(QStringLiteral("NOPERM"));
            mactrace(QStringLiteral("蓝牙权限被拒"));
            return 0;
        }
    } else if (r == 0) {
        out(QStringLiteral("DISCONNECTED"));
        return 0;
    }

    const int batt = readBattery(c, dev, 15.0);
    out(QStringLiteral("CONNECTED %1").arg(batt));
    return 0;
}

int macProbe()
{
    const SysBtInfo sys = systemBtState();
    mactrace(QStringLiteral("system bt: power=%1 connected=[%2] paired=[%3]")
                 .arg(sys.power).arg(sys.connected.join(QLatin1Char(','))).arg(sys.paired.join(QLatin1Char(','))));
    if (sys.power == 0) {
        out(QStringLiteral("BT_OFF"));
        return 0;
    }
    mactrace(QStringLiteral("paired VibeKey addrs: [%1]").arg(sys.pairedAddrs.join(QLatin1Char(','))));

    const int auth = btAuth();
    if (auth == 1 || auth == 2) {
        mactrace(QStringLiteral("蓝牙权限已被拒绝 (authorization=%1)").arg(auth));
        out(QStringLiteral("NOPERM"));
        return 0;
    }
    const bool pending = (auth != 3);

    VKBleCentral *c = [[VKBleCentral alloc] init];
    CBPeripheral *dev = nil;
    int r = connectedDeviceForStatus(c, true, &dev);
    if (r < 0) {
        if (pending && awaitAuthorization(25.0)) {
            r = connectedDeviceForStatus(c, true, &dev);
            if (r < 0) {
                mactrace(QStringLiteral("授权后重试失败"));
                dev = nil;
            }
        } else {
            mactrace(QStringLiteral("蓝牙权限被拒"));
            out(QStringLiteral("NOPERM"));
            return 0;
        }
    }

    if (dev) {
        const int batt = readBattery(c, dev, 15.0);
        out(QStringLiteral("CONNECTED %1").arg(batt));
        return 0;
    }

    if (hasVibeKeyName(sys.connected)) {
        out(QStringLiteral("PAIRED_BUSY"));
        return 0;
    }

    NSArray<NSDictionary *> *arr = [c scanForDuration:8.0];
    const bool scanTimeout = ([c stateCached] != CBManagerStatePoweredOn);
    NSMutableArray<CBPeripheral *> *strong = [NSMutableArray array];
    NSMutableArray<CBPeripheral *> *weak = [NSMutableArray array];
    NSMutableDictionary<NSString *, NSNumber *> *rssiMap = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSString *, NSString *> *nameMap = [NSMutableDictionary dictionary];
    for (NSDictionary *d in arr) {
        CBPeripheral *p = d[@"p"];
        NSString *nm = d[@"name"];
        NSNumber *rs = d[@"rssi"];
        NSArray<NSString *> *uu = d[@"uuids"];
        bool hasLed = false, hasHid = false;
        for (NSString *u in uu) {
            const std::string k = normUuidString(u);
            if (k == kLedSvcKey)
                hasLed = true;
            if (k == kHidSvcKey)
                hasHid = true;
        }
        NSString *key = p.identifier.UUIDString;
        rssiMap[key] = rs ?: @(-127);
        nameMap[key] = nm ?: @"";
        if (qs(nm).toLower().contains(QStringLiteral("vibekey")) || hasLed)
            [strong addObject:p];
        else if (hasHid)
            [weak addObject:p];
    }

    CBPeripheral *dev2 = nil;
    QString foundName;
    int foundRssi = -1;
    if (strong.count > 0) {
        dev2 = strong[0];
        NSString *key = dev2.identifier.UUIDString;
        foundName = qs(nameMap[key]);
        if (foundName.isEmpty())
            foundName = QStringLiteral("(no name)");
        foundRssi = [rssiMap[key] intValue];
    } else if (weak.count > 0) {
        CBPeripheral *cand = pickVibekeyStatus(c, weak, true);
        if (cand) {
            dev2 = cand;
            const QString nm = qs(cand.name);
            foundName = nm.isEmpty() ? QStringLiteral("VibeKey") : nm;
            foundRssi = [rssiMap[cand.identifier.UUIDString] intValue];
            mactrace(QStringLiteral("HID-only candidate verified as VibeKey: %1")
                         .arg(qs(cand.identifier.UUIDString)));
        }
    }

    if (dev2) {
        const QString foundAddr = qs(dev2.identifier.UUIDString).toUpper();
        mactrace(QStringLiteral("scan addr=%1 paired=[%2]")
                     .arg(foundAddr, sys.pairedAddrs.join(QLatin1Char(','))));
        if (!sys.pairedAddrs.isEmpty() && !foundAddr.isEmpty() && !sys.pairedAddrs.contains(foundAddr)) {
            out(QStringLiteral("SLOT_MISMATCH ") + foundAddr);
            return 0;
        }
        QString safeName = foundName.isEmpty() ? QStringLiteral("VibeKey") : foundName;
        safeName.replace(QLatin1Char(' '), QLatin1Char('_'));
        out(QStringLiteral("FOUND %1 %2").arg(safeName).arg(foundRssi));
        return 0;
    }

    if (scanTimeout) {
        out(QStringLiteral("NOPERM"));
        return 0;
    }
    if (!sys.pairedAddrs.isEmpty()) {
        out(QStringLiteral("PAIRED"));
        return 0;
    }
    out(QStringLiteral("DISCONNECTED"));
    return 0;
}

int macServe()
{
    VKBleCentral *c = [[VKBleCentral alloc] init];
    CBPeripheral *dev = nil;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        const int r = connectedDeviceForStatus(c, true, &dev);
        if (r < 0) {
            mactrace(QStringLiteral("serve adapter error: 蓝牙权限被拒"));
            dev = nil;
            break;
        }
        if (r > 0)
            break;
        dev = nil;
        mactrace(QStringLiteral("serve connect attempt %1/3: 设备不在已连接列表").arg(attempt));
        sleepMs(2000);
    }
    if (!dev) {
        mactrace(QStringLiteral("ERROR: VibeKey 不在系统已连接列表（蓝牙未连接或配对失效）"));
        return 1;
    }
    if (![c connectPeripheral:dev timeout:25.0]) {
        mactrace(QStringLiteral("ERROR: connect failed"));
        return 1;
    }
    if (![c isConnected:dev]) {
        mactrace(QStringLiteral("ERROR: connect returned but not connected"));
        return 1;
    }

    NSArray<CBService *> *svcs = nil;
    if (![c discoverServicesFor:dev
                       services:@[cbUuid(kUuidLedSvc)]
                        timeout:10.0
                         result:&svcs]) {
        mactrace(QStringLiteral("ERROR: discover services failed"));
        [c disconnectPeripheral:dev];
        return 1;
    }
    CBService *ledSvc = nil;
    for (CBService *s in svcs) {
        if (normUuid(s.UUID) == kLedSvcKey) {
            ledSvc = s;
            break;
        }
    }
    if (!ledSvc) {
        mactrace(QStringLiteral("ERROR: LED service not found"));
        [c disconnectPeripheral:dev];
        return 1;
    }
    CBCharacteristic *ledCh = nil;
    CBCharacteristic *cfgCh = nil;
    NSArray<CBCharacteristic *> *chars = nil;
    if ([c discoverCharacteristicsFor:dev service:ledSvc timeout:10.0 result:&chars]) {
        for (CBCharacteristic *ch in chars) {
            const std::string u = normUuid(ch.UUID);
            if (u == kLedCharKey)
                ledCh = ch;
            else if (u == kCfgCharKey)
                cfgCh = ch;
        }
    }
    if (!ledCh) {
        mactrace(QStringLiteral("ERROR: LED characteristic not found"));
        [c disconnectPeripheral:dev];
        return 1;
    }

    [c resetPeerDisconnected];
    out(QStringLiteral("READY"));

    std::mutex qmu;
    std::condition_variable qcv;
    std::deque<QString> q;
    bool eof = false;
    std::thread reader([&]() {
        char buf[1024];
        while (fgets(buf, sizeof(buf), stdin)) {
            {
                std::lock_guard<std::mutex> lk(qmu);
                q.push_back(QString::fromUtf8(buf).trimmed());
            }
            qcv.notify_one();
        }
        {
            std::lock_guard<std::mutex> lk(qmu);
            eof = true;
        }
        qcv.notify_one();
    });
    reader.detach();

    auto handleLed = [&](int st) {
        const QByteArray b(1, char(st & 0xFF));
        NSData *d = [NSData dataWithBytes:b.constData() length:1];
        BOOL ok = [c writeData:d peripheral:dev characteristic:ledCh withResponse:YES timeout:3.0];
        if (!ok)
            ok = [c writeData:d peripheral:dev characteristic:ledCh withResponse:NO timeout:1.0];
        out(ok ? QStringLiteral("OK state=%1").arg(st) : QStringLiteral("ERROR: write failed"));
    };
    auto handleRgb = [&](int k, int en, int r, int g, int b, int bri) {
        QByteArray pl;
        pl.append(char(k & 0xFF));
        pl.append(char(en & 0xFF));
        pl.append(char(r & 0xFF));
        pl.append(char(g & 0xFF));
        pl.append(char(b & 0xFF));
        pl.append(char(bri & 0xFF));
        const QByteArray frame = native_cfg::buildConfFrame(native_cfg::CONF_CMD_RGB_APPLY, 0, pl);
        NSData *d = [NSData dataWithBytes:frame.constData() length:(NSUInteger)frame.size()];
        const BOOL ok = cfgCh ? [c writeData:d
                            peripheral:dev
                        characteristic:cfgCh
                          withResponse:NO
                               timeout:1.0]
                              : NO;
        out(ok ? QStringLiteral("OK rgb") : QStringLiteral("ERROR: rgb write failed"));
    };
    auto handleClearAll = [&]() {
        /* 12-19 B 方案：CONF_CMD_RGB_CLEAR_ALL(0x07) 空 payload，固件一帧全灭三颗 */
        const QByteArray frame = native_cfg::buildConfFrame(
            native_cfg::CONF_CMD_RGB_CLEAR_ALL, 0, QByteArray());
        NSData *d = [NSData dataWithBytes:frame.constData() length:(NSUInteger)frame.size()];
        const BOOL ok = cfgCh ? [c writeData:d
                            peripheral:dev
                        characteristic:cfgCh
                          withResponse:NO
                               timeout:1.0]
                              : NO;
        out(ok ? QStringLiteral("OK clearall") : QStringLiteral("ERROR: clearall write failed"));
    };

    bool linkLost = false;
    for (;;) {
        QString line;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(qmu);
            qcv.wait_for(lk, std::chrono::milliseconds(200), [&]() {
                return !q.empty() || eof || [c peerDisconnected];
            });
            if ([c peerDisconnected]) {
                linkLost = true;
                break;
            }
            if (!q.empty()) {
                line = q.front();
                q.pop_front();
                have = true;
            } else if (eof) {
                break;
            }
        }
        if (!have)
            continue;
        if (line == QLatin1String("exit"))
            break;
        if (line.isEmpty())
            continue;
        if (line.startsWith(QLatin1String("led "))) {
            const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            bool ok = false;
            const int st = (parts.size() >= 2) ? parts.at(1).toInt(&ok) : 0;
            if (!ok)
                out(QStringLiteral("ERROR: bad state"));
            else
                handleLed(st);
        } else if (line == QLatin1String("clearall")) {
            handleClearAll();
        } else if (line.startsWith(QLatin1String("rgb "))) {
            const QStringList parts = line.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            if (parts.size() < 7) {
                out(QStringLiteral("ERROR: bad rgb args"));
            } else {
                int v[6] = {0, 0, 0, 0, 0, 0};
                bool okAll = true;
                for (int i = 0; i < 6; ++i) {
                    bool okOne = false;
                    v[i] = parts.at(i + 1).toInt(&okOne);
                    if (!okOne)
                        okAll = false;
                }
                if (!okAll)
                    out(QStringLiteral("ERROR: bad rgb args"));
                else
                    handleRgb(v[0], v[1], v[2], v[3], v[4], v[5]);
            }
        } else {
            out(QStringLiteral("ERROR: unknown command: ") + line);
        }
    }

    [c disconnectPeripheral:dev];
    sleepMs(100);
    out(QStringLiteral("BYE"));
    if (linkLost) {
        mactrace(QStringLiteral("看门狗判定链路断开，退出码 2"));
        return 2;
    }
    return 0;
}

struct DeviceInfo {
    bool valid = false;
    QString model;
    QString version;
    int battery = 0;
    int slot = 0;
};

DeviceInfo parseInfoText(const QString &text)
{
    DeviceInfo info;
    const QString trimmed = text.trimmed();
    const QStringList parts = trimmed.split(QLatin1Char('|'));
    if (parts.size() < 4)
        return info;
    bool okBat = false, okSlot = false;
    const int bat = parts.at(2).trimmed().toInt(&okBat);
    const int slot = parts.at(3).trimmed().toInt(&okSlot);
    if (!okBat || !okSlot)
        return info;
    info.valid = true;
    info.model = parts.at(0);
    info.version = parts.at(1);
    info.battery = bat;
    info.slot = slot;
    return info;
}

/* ble_config_worker_mac._find_device：已连接列表(名字 -> GATT 验证) -> 扫描(强判据 -> 弱判据 GATT 验证) */
CBPeripheral *findConfigDevice(VKBleCentral *c)
{
    [c waitForStateKnown:6.0];
    NSArray<CBPeripheral *> *cands = retrieveCandidates(c, true);
    for (CBPeripheral *d in cands) {
        if (qs(d.name).toLower().contains(QStringLiteral("vibekey"))) {
            mactrace(QStringLiteral("found connected device by name: %1 %2")
                         .arg(qs(d.identifier.UUIDString), qs(d.name)));
            return d;
        }
    }
    for (CBPeripheral *d in cands) {
        if (hasLedService(c, d, 8.0) == 1) {
            mactrace(QStringLiteral("found connected device by GATT: %1 %2")
                         .arg(qs(d.identifier.UUIDString), qs(d.name)));
            return d;
        }
    }

    mactrace(QStringLiteral("not in connected list, scanning ..."));
    NSArray<NSDictionary *> *arr = [c scanForDuration:12.0];
    NSMutableArray<CBPeripheral *> *strong = [NSMutableArray array];
    NSMutableArray<CBPeripheral *> *weak = [NSMutableArray array];
    for (NSDictionary *d in arr) {
        CBPeripheral *p = d[@"p"];
        NSString *nm = d[@"name"];
        NSArray<NSString *> *uu = d[@"uuids"];
        bool hasLed = false, hasHid = false;
        for (NSString *u in uu) {
            const std::string k = normUuidString(u);
            if (k == kLedSvcKey)
                hasLed = true;
            if (k == kHidSvcKey)
                hasHid = true;
        }
        if (qs(nm).toLower().contains(QStringLiteral("vibekey")) || hasLed)
            [strong addObject:p];
        else if (hasHid)
            [weak addObject:p];
    }
    if (strong.count > 0) {
        CBPeripheral *best = strong[0];
        mactrace(QStringLiteral("found by scan: %1").arg(qs(best.identifier.UUIDString)));
        return best;
    }
    for (CBPeripheral *d in weak) {
        if (hasLedService(c, d, 8.0) == 1) {
            mactrace(QStringLiteral("found by scan+GATT: %1").arg(qs(d.identifier.UUIDString)));
            return d;
        }
    }
    return nil;
}

struct CfgSession {
    VKBleCentral *c = nil;
    CBPeripheral *p = nil;
    CBCharacteristic *ledCh = nil;
    CBCharacteristic *cfgCh = nil;
    CBCharacteristic *rspCh = nil;
};

bool openCfgSession(CfgSession &s, QString *errOut)
{
    s.c = [[VKBleCentral alloc] init];
    [s.c waitForStateKnown:6.0];
    s.p = findConfigDevice(s.c);
    if (!s.p) {
        *errOut = QStringLiteral("RuntimeError: VibeKey BLE device not found (已配对且已连接?)");
        return false;
    }
    if (![s.c connectPeripheral:s.p timeout:25.0]) {
        *errOut = QStringLiteral("RuntimeError: connect failed");
        return false;
    }
    mactrace(QStringLiteral("connected: %1").arg([s.c isConnected:s.p] ? QStringLiteral("True")
                                                                       : QStringLiteral("False")));
    if (![s.c isConnected:s.p]) {
        *errOut = QStringLiteral("RuntimeError: connect returned but not connected");
        [s.c disconnectPeripheral:s.p];
        return false;
    }

    NSArray<CBService *> *svcs = nil;
    if (![s.c discoverServicesFor:s.p
                          services:@[cbUuid(kUuidLedSvc)]
                           timeout:10.0
                            result:&svcs]) {
        *errOut = QStringLiteral("RuntimeError: discover services failed");
        [s.c disconnectPeripheral:s.p];
        return false;
    }
    CBService *ledSvc = nil;
    for (CBService *sv in svcs) {
        if (normUuid(sv.UUID) == kLedSvcKey) {
            ledSvc = sv;
            break;
        }
    }
    if (!ledSvc) {
        *errOut = QStringLiteral("RuntimeError: LED service not found");
        [s.c disconnectPeripheral:s.p];
        return false;
    }
    NSArray<CBCharacteristic *> *chars = nil;
    if ([s.c discoverCharacteristicsFor:s.p service:ledSvc timeout:10.0 result:&chars]) {
        for (CBCharacteristic *ch in chars) {
            const std::string u = normUuid(ch.UUID);
            if (u == kLedCharKey)
                s.ledCh = ch;
            else if (u == kCfgCharKey)
                s.cfgCh = ch;
            else if (u == kRspCharKey)
                s.rspCh = ch;
        }
    }
    if (!s.cfgCh || !s.rspCh) {
        *errOut = QStringLiteral("RuntimeError: cfg/rsp characteristic not found");
        [s.c disconnectPeripheral:s.p];
        return false;
    }
    if (![s.c setNotify:YES peripheral:s.p characteristic:s.rspCh timeout:6.0]) {
        *errOut = QStringLiteral("RuntimeError: start_notify failed");
        [s.c disconnectPeripheral:s.p];
        return false;
    }
    return true;
}

void closeCfgSession(CfgSession &s)
{
    if (s.p)
        [s.c disconnectPeripheral:s.p];
    s.p = nil;
}

/* 发一条 CONF 帧并等待 notify 回包 >= expectLen（READ 额外多等 120ms 收齐分片）。 */
QByteArray sendConf(CfgSession &s, int cmd, int slot, const QByteArray &payload,
                    int expectLen, double timeout)
{
    [s.c clearNotify];
    const QByteArray frame = native_cfg::buildConfFrame(cmd, slot, payload);
    NSData *fd = [NSData dataWithBytes:frame.constData() length:(NSUInteger)frame.size()];
    const BOOL wrote = [s.c writeData:fd
                           peripheral:s.p
                       characteristic:s.cfgCh
                         withResponse:NO
                              timeout:2.0];
    mactrace(QStringLiteral("-> cmd=%1 slot=%2 frame=%3B wrote=%4")
                 .arg(cmd).arg(slot).arg(frame.size()).arg(wrote ? 1 : 0));
    if (!wrote)
        return QByteArray();

    double waited = 0.0;
    const double step = 0.05;
    while (waited < timeout) {
        if ((int)[s.c notifyLength] >= expectLen) {
            if (cmd == native_cfg::CONF_CMD_READ && (int)[s.c notifyLength] < kCfgReadLenNew)
                sleepMs(120);
            break;
        }
        sleepMs(50);
        waited += step;
    }
    NSData *snap = [s.c notifySnapshot];
    const QByteArray data((const char *)snap.bytes, (int)snap.length);
    mactrace(QStringLiteral("<- %1B (waited %2s)").arg((int)snap.length).arg(waited, 0, 'f', 2));
    return data;
}

int parseSlotValue(const QString &slotArg, bool hasSlotArg)
{
    if (!hasSlotArg)
        return 0xFF;
    bool ok = false;
    const int v = slotArg.toInt(&ok);
    return ok ? v : 0xFF;
}

struct SlotPrep {
    int slot = 0;
    int noted = 0;   // 非 0 时输出 "SLOT n"(1~3)
};

/* 与旧脚本 _prepare_slot/_resolve_slot 等价：显式槽 0~2 跳过 INFO；否则发 INFO 并解析激活槽 */
SlotPrep prepareSlot(CfgSession &s, const QString &slotArg, bool hasSlotArg)
{
    SlotPrep prep;
    const int sv = parseSlotValue(slotArg, hasSlotArg);
    DeviceInfo info;
    if (sv < 0 || sv > 2) {
        const QByteArray raw = sendConf(s, native_cfg::CONF_CMD_INFO, 0, QByteArray(), 8, kInfoTimeout);
        info = parseInfoText(QString::fromUtf8(raw));
        if (info.valid && !info.version.isEmpty())
            out(QStringLiteral("VERSION ") + info.version);
    } else {
        mactrace(QStringLiteral("SKIP INFO (explicit slot)"));
    }
    if (sv >= 0 && sv <= 2) {
        prep.slot = sv;
        prep.noted = 0;
        return prep;
    }
    if (info.valid && info.slot >= 1 && info.slot <= 4) {
        prep.slot = info.slot - 1;
        prep.noted = info.slot;
        return prep;
    }
    mactrace(QStringLiteral("WARN: INFO slot parse failed, fallback slot=1"));
    prep.slot = 0;
    prep.noted = 1;
    return prep;
}

int macCmdRead(const QString &slotArg, bool hasSlotArg)
{
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    const SlotPrep prep = prepareSlot(s, slotArg, hasSlotArg);
    if (prep.noted)
        out(QStringLiteral("SLOT %1").arg(prep.noted));
    const QByteArray resp = sendConf(s, native_cfg::CONF_CMD_READ, prep.slot,
                                     QByteArray(), kCfgReadLenOld, kReplyTimeout);
    closeCfgSession(s);
    if (resp.size() < kCfgReadLenOld) {
        out(QStringLiteral("ERROR:设备无响应 (收到 %1B)").arg(resp.size()));
        return 1;
    }
    QJsonObject cfg;
    QString perr;
    if (!native_cfg::parseReadResponse(resp, cfg, &perr)) {
        out(QStringLiteral("ERROR:") + perr);
        return 1;
    }
    out(QString::fromUtf8(QJsonDocument(cfg).toJson(QJsonDocument::Compact)));
    out(QStringLiteral("DONE"));
    return 0;
}

int macCmdWrite(const QString &configPath, const QString &slotArg, bool hasSlotArg)
{
    QFile f(configPath);
    if (!f.open(QIODevice::ReadOnly)) {
        out(QStringLiteral("ERROR:FileNotFoundError: ") + f.errorString());
        return 1;
    }
    QJsonParseError jerr;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &jerr);
    f.close();
    if (jerr.error != QJsonParseError::NoError || !doc.isObject()) {
        out(QStringLiteral("ERROR:JSONDecodeError: ") + jerr.errorString());
        return 1;
    }
    QByteArray payload;
    QString berr;
    if (!native_cfg::buildWritePayload(doc.object(), payload, &berr)) {
        out(QStringLiteral("ERROR:") + berr);
        return 1;
    }
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    const SlotPrep prep = prepareSlot(s, slotArg, hasSlotArg);
    if (prep.noted)
        out(QStringLiteral("SLOT %1").arg(prep.noted));
    /* 01-01: 旧固件包长兼容 —— payload 330 对 <1.3.40 固件被静默丢弃，无回包时降级 317 */
    int usedLen = 0;
    QByteArray resp;
    const bool ok = native_cfg::sendWriteCompat(payload, 0,
        [&](int len) {
            return sendConf(s, native_cfg::CONF_CMD_WRITE, prep.slot, payload.left(len),
                            1, kReplyTimeout);
        }, &usedLen, &resp);
    closeCfgSession(s);
    if (!ok) {
        if (resp.isEmpty()) {
            out(QStringLiteral("ERROR:设备无响应 (收到 %1B)").arg(resp.size()));
            return 1;
        }
        out(QStringLiteral("ERROR:Device rejected config (resp=%1)")
                .arg(QString::fromLatin1(resp.toHex())));
        return 1;
    }
    if (usedLen < payload.size())
        mactrace(QStringLiteral("legacy firmware compat: write payload %1/%2B")
                     .arg(usedLen).arg(payload.size()));
    out(QStringLiteral("DONE"));
    return 0;
}

int macCmdReset(const QString &slotArg, bool hasSlotArg)
{
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    const SlotPrep prep = prepareSlot(s, slotArg, hasSlotArg);
    if (prep.noted)
        out(QStringLiteral("SLOT %1").arg(prep.noted));
    const QByteArray resp = sendConf(s, native_cfg::CONF_CMD_RESET, prep.slot, QByteArray(),
                                     1, kReplyTimeout);
    closeCfgSession(s);
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        out(QStringLiteral("DONE"));
        return 0;
    }
    out(QStringLiteral("ERROR:Device rejected reset (resp=%1)")
            .arg(QString::fromLatin1(resp.toHex())));
    return 1;
}

int macCmdLed(int state)
{
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    QByteArray payload;
    payload.append(char(state & 0xFF));
    const QByteArray resp = sendConf(s, native_cfg::CONF_CMD_LED, 0, payload, 1, kReplyTimeout);
    closeCfgSession(s);
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        out(QStringLiteral("DONE"));
        return 0;
    }
    out(QStringLiteral("ERROR:Device rejected LED (resp=%1)")
            .arg(QString::fromLatin1(resp.toHex())));
    return 1;
}

int macCmdRgb(int k, int on, int r, int g, int b, int bri)
{
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    QByteArray payload;
    payload.append(char(k & 0xFF));
    payload.append(char(on & 0xFF));
    payload.append(char(r & 0xFF));
    payload.append(char(g & 0xFF));
    payload.append(char(b & 0xFF));
    payload.append(char(bri & 0xFF));
    const QByteArray resp = sendConf(s, native_cfg::CONF_CMD_RGB_APPLY, 0, payload,
                                     2, kReplyTimeout);
    closeCfgSession(s);
    if (resp.size() >= 1 && quint8(resp.at(0)) == 0x00) {
        const int eff = (resp.size() >= 2) ? int(quint8(resp.at(1))) : -1;
        out(QStringLiteral("DONE eff_bri=%1").arg(eff));
        return 0;
    }
    out(QStringLiteral("ERROR:Device rejected RGB (resp=%1)")
            .arg(QString::fromLatin1(resp.toHex())));
    return 1;
}

int macCmdInfo()
{
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    const QByteArray resp = sendConf(s, native_cfg::CONF_CMD_INFO, 0, QByteArray(), 8, kInfoTimeout);
    closeCfgSession(s);
    const QString text = QString::fromUtf8(resp);
    if (!text.isEmpty()) {
        out(QStringLiteral("INFO:") + text.trimmed());
        return 0;
    }
    out(QStringLiteral("ERROR:no info reply"));
    return 1;
}

bool readSlotForCopy(CfgSession &s, int slot, QJsonObject *obj, QString *errOut)
{
    const QByteArray resp = sendConf(s, native_cfg::CONF_CMD_READ, slot, QByteArray(),
                                     kCfgReadLenOld, kReplyTimeout);
    if (resp.size() < kCfgReadLenOld) {
        mactrace(QStringLiteral("ERROR: READ 回包未收到 —— 回包需固件 ATT MTU>=327"));
        *errOut = QStringLiteral("no READ response for slot %1").arg(slot + 1);
        return false;
    }
    return native_cfg::parseReadResponse(resp, *obj, errOut);
}

/* 槽位复制（旧 mac 脚本没有该子命令；这里与 Windows 版保持一致补上） */
int macCmdCopy(int srcSlot, int dstSlot)
{
    CfgSession s;
    QString err;
    if (!openCfgSession(s, &err)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + err);
        return 1;
    }
    QJsonObject src, dst;
    QString perr;
    if (!readSlotForCopy(s, srcSlot, &src, &perr)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + perr);
        return 1;
    }
    if (srcSlot == dstSlot) {
        dst = src;
    } else if (!readSlotForCopy(s, dstSlot, &dst, &perr)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + perr);
        return 1;
    }
    QByteArray payload;
    if (!native_cfg::buildWritePayload(native_cfg::mergeSlotConfig(src, dst), payload, &perr)) {
        closeCfgSession(s);
        out(QStringLiteral("ERROR:") + perr);
        return 1;
    }
    /* 01-01: 旧固件包长兼容 —— 无回包时按 [494,330,317] 阶梯降级 */
    int usedLen = 0;
    QByteArray resp;
    const bool ok = native_cfg::sendWriteCompat(payload, 0,
        [&](int len) {
            return sendConf(s, native_cfg::CONF_CMD_WRITE, dstSlot, payload.left(len),
                            1, kReplyTimeout);
        }, &usedLen, &resp);
    closeCfgSession(s);
    if (!ok) {
        if (resp.isEmpty()) {
            out(QStringLiteral("ERROR:设备无响应 (收到 %1B)").arg(resp.size()));
            return 1;
        }
        out(QStringLiteral("ERROR:Device rejected config (resp=%1)")
                .arg(QString::fromLatin1(resp.toHex())));
        return 1;
    }
    out(QStringLiteral("DONE"));
    return 0;
}

} // namespace

namespace native_ble {

int runLed(const QStringList &args)
{
    if (args.isEmpty()) {
        out(QStringLiteral("Usage: ble_status_worker_mac.py status|probe|serve"));
        return 1;
    }
    const QString cmd = args.at(0);
    if (cmd == QLatin1String("status"))
        return macStatus();
    if (cmd == QLatin1String("probe"))
        return macProbe();
    if (cmd == QLatin1String("serve"))
        return macServe();
    out(QStringLiteral("ERROR: unknown command: ") + cmd);
    return 1;
}

int runConfig(const QStringList &args)
{
    if (args.isEmpty()) {
        out(QStringLiteral("Usage: ble_config_worker_mac.py read|write|reset|led|rgb|info ..."));
        return 1;
    }
    const QString cmd = args.at(0);
    if (cmd == QLatin1String("read")) {
        const bool has = args.size() >= 2;
        return macCmdRead(has ? args.at(1) : QString(), has);
    }
    if (cmd == QLatin1String("write")) {
        if (args.size() < 2) {
            out(QStringLiteral("ERROR:Usage: ... write <config.json> [slot]"));
            return 1;
        }
        const bool has = args.size() >= 3;
        return macCmdWrite(args.at(1), has ? args.at(2) : QString(), has);
    }
    if (cmd == QLatin1String("reset")) {
        const bool has = args.size() >= 2;
        return macCmdReset(has ? args.at(1) : QString(), has);
    }
    if (cmd == QLatin1String("led")) {
        if (args.size() < 2) {
            out(QStringLiteral("ERROR:IndexError: missing led state"));
            return 1;
        }
        bool ok = false;
        const int st = args.at(1).toInt(&ok);
        if (!ok) {
            out(QStringLiteral("ERROR:ValueError: bad led state"));
            return 1;
        }
        return macCmdLed(st);
    }
    if (cmd == QLatin1String("rgb")) {
        if (args.size() < 7) {
            out(QStringLiteral("ERROR:IndexError: rgb needs 6 args"));
            return 1;
        }
        int v[6] = {0, 0, 0, 0, 0, 0};
        bool okAll = true;
        for (int i = 0; i < 6; ++i) {
            bool ok = false;
            v[i] = args.at(i + 1).toInt(&ok);
            if (!ok)
                okAll = false;
        }
        if (!okAll) {
            out(QStringLiteral("ERROR:ValueError: bad rgb args"));
            return 1;
        }
        return macCmdRgb(v[0], v[1], v[2], v[3], v[4], v[5]);
    }
    if (cmd == QLatin1String("info"))
        return macCmdInfo();
    if (cmd == QLatin1String("copy")) {
        if (args.size() < 3) {
            out(QStringLiteral("ERROR:Usage: ... copy <src_slot> <dst_slot>"));
            return 1;
        }
        bool ok1 = false, ok2 = false;
        const int src = args.at(1).toInt(&ok1);
        const int dst = args.at(2).toInt(&ok2);
        if (!ok1 || !ok2) {
            out(QStringLiteral("ERROR:ValueError: bad copy args"));
            return 1;
        }
        return macCmdCopy(src, dst);
    }
    out(QStringLiteral("ERROR:Unknown command: ") + cmd);
    return 1;
}

/* 蓝牙 OTA 目前只有 Windows 原生实现（WinRT）；macOS 走 USB OTA。 */
int runOtaBle(const QStringList &)
{
    out(QStringLiteral("ERROR:蓝牙 OTA 目前仅支持 Windows 版上位机，请使用 USB 升级"));
    return 2;
}

} // namespace native_ble
