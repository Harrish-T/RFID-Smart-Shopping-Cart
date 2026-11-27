/*
  SMART SHOPPING CART 2.2 - OPTIMISED (ADJUSTABLE BUDGET)
  ----------------------------------------------------------
  RFID card : Noodles       UID C3 D9 F2 06  Rs40
  RFID tag  : Pencil Pouch  UID 1E 63 6A 06  Rs100

  ADD D2, REMOVE D3, RESET D4 (INPUT_PULLUP to GND)
  LCD: LiquidCrystal(5, 6, 7, 8, A0, A1)
  Active 5V buzzer: A2 (only direct-drive if current <= 20 mA)
  RC522: SDA/SS D10, RST D9, MOSI D11, MISO D12, SCK D13
  RC522 POWER MUST BE 3.3V. Use existing level shifters/dividers
  on D10, D9, D11 and D13; MISO can connect directly to D12.

  Reset behaviour:
   - Short single press: clear cart after 650 ms (or immediately if finalised).
   - Hold RESET >= 2 seconds (before checkout): enter budget settings.
   - In budget settings: ADD +Rs50; REMOVE -Rs50; short RESET saves.
   - Double press within 650 ms: finalise, apply discount, print receipt,
     sound short-short-long, and lock the cart.
   - After checkout, ADD/REMOVE browse LCD receipt pages without editing.
   - Final bill stays locked until RESET starts a new transaction.

  Features: user-adjustable hard budget saved in EEPROM, automatic discount at checkout,
  distinct active-buzzer patterns, checkout lock, itemised serial receipt,
  two-slot EEPROM cart recovery with CRC and commit-last write.

  Optimisations over 2.1:
   - Explicit C++ function prototypes guard against Arduino .ino auto-prototype errors.
   - Avoid unnecessary EEPROM writes on repeated unknown RFID scans/empty resets.
   - Play near-budget warning only when entering the 80% threshold.
   - Use one millis() reading per button scan for consistent debounce timing.
   - Retain EXACT 2.1 cart and budget EEPROM layouts for in-place recovery.

  Library: MFRC522 (GithubCommunity), SPI, LiquidCrystal, EEPROM.
*/

#include <SPI.h>
#include <MFRC522.h>
#include <LiquidCrystal.h>
#include <EEPROM.h>
#include <stddef.h>

// -------------------- CONFIGURATION --------------------
const uint16_t DEFAULT_BUDGET_RS = 500;       // Used on first boot
const uint16_t MIN_BUDGET_RS = 50;
const uint16_t MAX_BUDGET_RS = 10000;
const uint16_t BUDGET_STEP_RS = 50;
const unsigned long HOLD_RESET_MS = 2000;
const uint8_t DISCOUNT_PERCENT = 10;         // Automatic discount on eligible bill
const uint16_t MIN_DISCOUNT_SUBTOTAL_RS = 200;
const uint8_t MAX_QUANTITY_PER_PRODUCT = 99;
const unsigned long DOUBLE_RESET_MS = 650;
const unsigned long DEBOUNCE_MS = 40;

// -------------------- EXISTING CONNECTIONS --------------------
const byte RFID_SS_PIN = 10;
const byte RFID_RST_PIN = 9;
const byte ADD_PIN = 2;
const byte REMOVE_PIN = 3;
const byte RESET_PIN = 4;
const byte BUZZER_PIN = A2;

MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
LiquidCrystal lcd(5, 6, 7, 8, A0, A1);

struct Product {
  const char *name;
  byte uid[4];
  uint16_t price;
  byte quantity;
};

// Keep SavedCart above ALL function definitions. Arduino IDE generates
// function prototypes automatically, and their parameter types must
// already be declared when those prototypes are inserted.
struct __attribute__((packed)) SavedCart {
  byte magic;
  byte version;
  uint32_t sequence;
  byte quantities[2];
  int8_t selected;
  byte finalised;
  uint16_t crc;
};

// Stored separately so older Smart Cart 2.0 cart data remains compatible.
// Two copies are alternated to protect against interrupted EEPROM writes.
struct __attribute__((packed)) SavedBudget {
  byte magic;
  byte version;
  uint32_t sequence;
  uint16_t limitRs;
  uint16_t crc;
};

// Preserve the exact EEPROM binary layouts used by version 2.1.
static_assert(sizeof(SavedCart) == 12, "Cart EEPROM format changed");
static_assert(sizeof(SavedBudget) == 10, "Budget EEPROM format changed");

Product products[] = {
  {"Noodles",      {0xC3, 0xD9, 0xF2, 0x06},  40, 0}, // RFID card
  {"Pencil Pouch", {0x1E, 0x63, 0x6A, 0x06}, 100, 0}  // RFID keyfob
};
const byte PRODUCT_COUNT = sizeof(products) / sizeof(products[0]);
int8_t selectedProduct = -1;
bool billFinalised = false;
uint16_t budgetLimitRs = DEFAULT_BUDGET_RS;
bool budgetEditMode = false;
uint16_t editingBudgetRs = DEFAULT_BUDGET_RS;
unsigned long resetPressStartedMs = 0;
bool resetLongPressHandled = false;
byte receiptPage = 0; // ADD/REMOVE browse the locked receipt after checkout
const byte RECEIPT_PAGES = 5;

const byte buttonPins[3] = {ADD_PIN, REMOVE_PIN, RESET_PIN};
byte lastReading[3] = {HIGH, HIGH, HIGH};
byte stableState[3] = {HIGH, HIGH, HIGH};
unsigned long lastChangeMs[3] = {0, 0, 0};

bool resetAwaitingSecondPress = false;
unsigned long firstResetPressMs = 0;
bool temporaryMessage = false;
unsigned long temporaryMessageEndMs = 0;

// Explicit declaration for plain C++ compilers (Arduino generates prototypes).
void showCart();

// -------------------- NON-BLOCKING ACTIVE-BUZZER PATTERNS --------------------
// Active buzzer: different rhythms, NOT different musical pitches.
enum SoundKind {
  SOUND_SCAN, SOUND_ADD, SOUND_REMOVE, SOUND_INVALID,
  SOUND_NEAR_BUDGET, SOUND_LIMIT, SOUND_FINAL, SOUND_RESET, SOUND_LOCKED
};

// Explicit prototypes for functions with user-defined parameter types.
// Arduino IDE can otherwise auto-generate declarations above their types,
// causing errors such as: SavedCart does not name a type.
uint16_t calculateCrc(const SavedCart &record);
bool validRecord(const SavedCart &record);
uint16_t calculateBudgetCrc(const SavedBudget &record);
bool validBudget(const SavedBudget &record);
bool matchesUID(const Product &product);
void playSound(SoundKind kind);
struct SoundPattern {
  byte count;
  uint16_t onMs;
  uint16_t gapMs;
  uint16_t lastOnMs;
};
SoundPattern currentSound = {0, 0, 0, 0};
bool soundActive = false;
bool buzzerOn = false;
byte pulseNumber = 0;
unsigned long soundChangedMs = 0;

void playSound(SoundKind kind) {
  switch (kind) {
    case SOUND_SCAN:        currentSound = {1, 65, 80, 65}; break;
    case SOUND_ADD:         currentSound = {1, 115, 80, 115}; break;
    case SOUND_REMOVE:      currentSound = {2, 65, 85, 65}; break;
    case SOUND_INVALID:     currentSound = {3, 55, 70, 55}; break;
    case SOUND_NEAR_BUDGET: currentSound = {2, 150, 85, 150}; break;
    case SOUND_LIMIT:       currentSound = {3, 190, 100, 190}; break;
    case SOUND_FINAL:       currentSound = {3, 80, 120, 360}; break;
    case SOUND_RESET:       currentSound = {1, 240, 80, 240}; break;
    case SOUND_LOCKED:      currentSound = {2, 135, 100, 135}; break;
  }
  pulseNumber = 0;
  soundActive = true;
  buzzerOn = true;
  soundChangedMs = millis();
  digitalWrite(BUZZER_PIN, HIGH);
}

void updateBuzzer() {
  if (!soundActive) return;
  const unsigned long now = millis();
  const unsigned long elapsed = now - soundChangedMs;

  if (buzzerOn) {
    const uint16_t currentDuration =
      (pulseNumber == currentSound.count - 1) ? currentSound.lastOnMs : currentSound.onMs;
    if (elapsed >= currentDuration) {
      digitalWrite(BUZZER_PIN, LOW);
      buzzerOn = false;
      pulseNumber++;
      soundChangedMs = now;
      if (pulseNumber >= currentSound.count) soundActive = false;
    }
  } else if (elapsed >= currentSound.gapMs) {
    digitalWrite(BUZZER_PIN, HIGH);
    buzzerOn = true;
    soundChangedMs = now;
  }
}

// -------------------- CART CALCULATIONS --------------------
uint32_t cartSubtotal() {
  uint32_t sum = 0;
  for (byte i = 0; i < PRODUCT_COUNT; i++) {
    sum += (uint32_t)products[i].price * products[i].quantity;
  }
  return sum;
}

uint16_t itemCount() {
  uint16_t count = 0;
  for (byte i = 0; i < PRODUCT_COUNT; i++) count += products[i].quantity;
  return count;
}

uint32_t discountAmount() {
  const uint32_t subtotal = cartSubtotal();
  if (subtotal < MIN_DISCOUNT_SUBTOTAL_RS) return 0;
  return subtotal * DISCOUNT_PERCENT / 100UL; // Whole-rupee discount, rounded down
}

uint32_t amountPayable() {
  return cartSubtotal() - discountAmount();
}

// -------------------- EEPROM: TWO VALIDATED SAVE SLOTS --------------------
// Commit marker is written LAST. If power fails mid-write, the previous
// slot normally stays valid. This is a prototype safeguard, not a guarantee
// against every possible electrical or memory fault.
const byte SAVE_MAGIC = 0xA7;
const byte SAVE_VERSION = 2;

int8_t latestSaveSlot = -1;
uint32_t latestSaveSequence = 0;

uint16_t calculateCrc(const SavedCart &record) {
  uint16_t crc = 0xFFFF;
  const byte *bytes = reinterpret_cast<const byte *>(&record);
  // Do not include the commit marker or the stored CRC.
  for (size_t i = 1; i < offsetof(SavedCart, crc); i++) {
    crc ^= (uint16_t)bytes[i] << 8;
    for (byte bit = 0; bit < 8; bit++) {
      crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

bool validRecord(const SavedCart &r) {
  if (r.magic != SAVE_MAGIC || r.version != SAVE_VERSION) return false;
  if (r.finalised > 1 || r.selected < -1 || r.selected >= (int8_t)PRODUCT_COUNT) return false;
  for (byte i = 0; i < PRODUCT_COUNT; i++) {
    if (r.quantities[i] > MAX_QUANTITY_PER_PRODUCT) return false;
  }
  return calculateCrc(r) == r.crc;
}

bool restoreCart() {
  SavedCart first, second;
  EEPROM.get(0, first);
  EEPROM.get(sizeof(SavedCart), second);
  const bool firstValid = validRecord(first);
  const bool secondValid = validRecord(second);

  if (!firstValid && !secondValid) return false;

  // Signed difference handles normal sequence wrap-around on AVR-GCC.
  const bool useSecond = secondValid &&
    (!firstValid || (int32_t)(second.sequence - first.sequence) > 0);
  const SavedCart &record = useSecond ? second : first;

  latestSaveSlot = useSecond ? 1 : 0;
  latestSaveSequence = record.sequence;
  for (byte i = 0; i < PRODUCT_COUNT; i++) {
    products[i].quantity = record.quantities[i];
  }
  selectedProduct = record.selected;
  billFinalised = (record.finalised == 1);
  receiptPage = 0;
  return true;
}

void saveCart() {
  SavedCart record;
  record.magic = SAVE_MAGIC;
  record.version = SAVE_VERSION;
  record.sequence = ++latestSaveSequence;
  for (byte i = 0; i < PRODUCT_COUNT; i++) {
    record.quantities[i] = products[i].quantity;
  }
  record.selected = selectedProduct;
  record.finalised = billFinalised ? 1 : 0;
  record.crc = calculateCrc(record);

  const int8_t destinationSlot = (latestSaveSlot == 0) ? 1 : 0;
  const int address = destinationSlot * sizeof(SavedCart);
  const byte *bytes = reinterpret_cast<const byte *>(&record);

  EEPROM.update(address, 0x00); // Invalidate target slot before editing it
  for (size_t i = 1; i < sizeof(SavedCart); i++) {
    EEPROM.update(address + i, bytes[i]);
  }
  EEPROM.update(address, SAVE_MAGIC); // Commit LAST
  latestSaveSlot = destinationSlot;
}

// -------------------- EEPROM: USER'S BUDGET --------------------
// Existing cart slots remain at addresses 0 and sizeof(SavedCart).
// Budget copies start at addresses 64 and 64+sizeof(SavedBudget).
const int BUDGET_EEPROM_BASE = 64;
const byte BUDGET_SAVE_MAGIC = 0xB6;
const byte BUDGET_SAVE_VERSION = 1;
int8_t latestBudgetSlot = -1;
uint32_t latestBudgetSequence = 0;

uint16_t calculateBudgetCrc(const SavedBudget &record) {
  uint16_t crc = 0xFFFF;
  const byte *bytes = reinterpret_cast<const byte *>(&record);
  for (size_t i = 1; i < offsetof(SavedBudget, crc); i++) {
    crc ^= (uint16_t)bytes[i] << 8;
    for (byte bit = 0; bit < 8; bit++) {
      crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
    }
  }
  return crc;
}

bool validBudget(const SavedBudget &record) {
  if (record.magic != BUDGET_SAVE_MAGIC ||
      record.version != BUDGET_SAVE_VERSION) return false;
  if (record.limitRs < MIN_BUDGET_RS || record.limitRs > MAX_BUDGET_RS ||
      record.limitRs % BUDGET_STEP_RS != 0) return false;
  return record.crc == calculateBudgetCrc(record);
}

bool restoreBudget() {
  SavedBudget a, b;
  EEPROM.get(BUDGET_EEPROM_BASE, a);
  EEPROM.get(BUDGET_EEPROM_BASE + sizeof(SavedBudget), b);
  const bool okA = validBudget(a);
  const bool okB = validBudget(b);
  if (!okA && !okB) {
    budgetLimitRs = DEFAULT_BUDGET_RS;
    return false;
  }
  const bool useB = okB && (!okA || (int32_t)(b.sequence - a.sequence) > 0);
  const SavedBudget &record = useB ? b : a;
  budgetLimitRs = record.limitRs;
  latestBudgetSlot = useB ? 1 : 0;
  latestBudgetSequence = record.sequence;
  return true;
}

void saveBudget() {
  SavedBudget record;
  record.magic = BUDGET_SAVE_MAGIC;
  record.version = BUDGET_SAVE_VERSION;
  record.sequence = ++latestBudgetSequence;
  record.limitRs = budgetLimitRs;
  record.crc = calculateBudgetCrc(record);

  const int8_t slot = (latestBudgetSlot == 0) ? 1 : 0;
  const int address = BUDGET_EEPROM_BASE + slot * sizeof(SavedBudget);
  const byte *bytes = reinterpret_cast<const byte *>(&record);
  EEPROM.update(address, 0x00);
  for (size_t i = 1; i < sizeof(SavedBudget); i++) {
    EEPROM.update(address + i, bytes[i]);
  }
  EEPROM.update(address, BUDGET_SAVE_MAGIC);
  latestBudgetSlot = slot;
}

void showBudgetEditor() {
  lcd.clear();
  lcd.print(F("SET BUDGET"));
  lcd.setCursor(0, 1);
  lcd.print(F("Rs"));
  lcd.print(editingBudgetRs);
  lcd.print(F(" +/-50"));
}

void enterBudgetEditor() {
  if (billFinalised) {
    playSound(SOUND_LOCKED);
    showCart();
    Serial.println(F("Bill locked. Tap RESET to start a new cart first."));
    return;
  }
  resetAwaitingSecondPress = false;
  budgetEditMode = true;
  editingBudgetRs = budgetLimitRs;
  showBudgetEditor();
  playSound(SOUND_SCAN);
  Serial.println(F("BUDGET SETTINGS: ADD +50, REMOVE -50, RESET save."));
}

void saveBudgetEditor() {
  if (!budgetEditMode) return;
  budgetEditMode = false;
  if (budgetLimitRs != editingBudgetRs) {
    budgetLimitRs = editingBudgetRs;
    saveBudget();
  }
  lcd.clear();
  lcd.print(F("BUDGET SAVED"));
  lcd.setCursor(0, 1);
  lcd.print(F("LIMIT Rs"));
  lcd.print(budgetLimitRs);
  temporaryMessage = true;
  temporaryMessageEndMs = millis() + 1100;
  playSound(SOUND_RESET);
  Serial.print(F("NEW BUDGET: Rs"));
  Serial.println(budgetLimitRs);
}

void changeBudget(bool increase) {
  if (!budgetEditMode) return;
  if (increase) {
    if (editingBudgetRs <= MAX_BUDGET_RS - BUDGET_STEP_RS) {
      editingBudgetRs += BUDGET_STEP_RS;
    } else {
      playSound(SOUND_INVALID);
    }
  } else {
    // Never set a hard limit below the cart's existing pre-discount subtotal.
    if (editingBudgetRs >= MIN_BUDGET_RS + BUDGET_STEP_RS &&
        (uint32_t)(editingBudgetRs - BUDGET_STEP_RS) >= cartSubtotal()) {
      editingBudgetRs -= BUDGET_STEP_RS;
    } else {
      playSound(SOUND_INVALID);
      Serial.println(F("Budget cannot be lower than current cart subtotal."));
    }
  }
  showBudgetEditor();
}

// -------------------- LCD & RECEIPT --------------------
// While the bill is finalised, ADD/REMOVE navigate receipt pages without
// changing quantities. RESET starts a fresh shopping session.
void showReceiptPage() {
  lcd.clear();
  lcd.setCursor(0, 0);
  if (receiptPage == 0) {
    lcd.print(F("FINAL BILL"));
    lcd.setCursor(0, 1);
    lcd.print(F("PAY Rs"));
    lcd.print(amountPayable());
    lcd.print(F(" I"));
    lcd.print(itemCount());
  } else if (receiptPage == 1 || receiptPage == 2) {
    const Product &p = products[receiptPage - 1];
    lcd.print(p.name);
    lcd.print(F(" x"));
    lcd.print(p.quantity);
    lcd.setCursor(0, 1);
    lcd.print(F("Rs"));
    lcd.print(p.price);
    lcd.print(F(" = Rs"));
    lcd.print((uint32_t)p.price * p.quantity);
  } else if (receiptPage == 3) {
    lcd.print(F("DISCOUNT "));
    lcd.print((cartSubtotal() >= MIN_DISCOUNT_SUBTOTAL_RS) ? DISCOUNT_PERCENT : 0);
    lcd.print('%');
    lcd.setCursor(0, 1);
    lcd.print(F("SAVE Rs"));
    lcd.print(discountAmount());
  } else {
    lcd.print(F("BUDGET Rs"));
    lcd.print(budgetLimitRs);
    lcd.setCursor(0, 1);
    lcd.print(F("PAY Rs"));
    lcd.print(amountPayable());
  }
}

void showCart() {
  temporaryMessage = false;
  if (budgetEditMode) {
    showBudgetEditor();
    return;
  }
  if (billFinalised) {
    showReceiptPage();
    return;
  }
  lcd.clear();
  lcd.setCursor(0, 0);

  if (selectedProduct < 0) {
    lcd.print(F("SCAN PRODUCT"));
    lcd.setCursor(0, 1);
    lcd.print(F("Rs"));
    lcd.print(cartSubtotal());
    lcd.print(F(" / Rs"));
    lcd.print(budgetLimitRs);
  } else {
    const Product &p = products[selectedProduct];
    lcd.print(p.name);
    lcd.print(F(" x"));
    lcd.print(p.quantity);
    lcd.setCursor(0, 1);
    lcd.print(F("Rs"));
    lcd.print(p.price);
    lcd.print(F(" T:Rs"));
    lcd.print(cartSubtotal());
  }
}

void showTemporary(const __FlashStringHelper *line1,
                   const __FlashStringHelper *line2, uint16_t durationMs) {
  lcd.clear();
  lcd.print(line1);
  lcd.setCursor(0, 1);
  lcd.print(line2);
  temporaryMessage = true;
  temporaryMessageEndMs = millis() + durationMs;
}

void updateTemporary() {
  if (temporaryMessage &&
      (int32_t)(millis() - temporaryMessageEndMs) >= 0) {
    showCart();
  }
}

void printCartStatus() {
  Serial.print(F("Cart: Noodles x"));
  Serial.print(products[0].quantity);
  Serial.print(F(", Pencil Pouch x"));
  Serial.print(products[1].quantity);
  Serial.print(F(" | Subtotal Rs"));
  Serial.print(cartSubtotal());
  Serial.print(F(" / Budget Rs"));
  Serial.println(budgetLimitRs);
}

void printFinalReceipt() {
  Serial.println();
  Serial.println(F("========== FINAL RECEIPT =========="));
  for (byte i = 0; i < PRODUCT_COUNT; i++) {
    Serial.print(products[i].name);
    Serial.print(F(" | Qty: "));
    Serial.print(products[i].quantity);
    Serial.print(F(" | Rs"));
    Serial.print(products[i].price);
    Serial.print(F(" each | Rs"));
    Serial.println((uint32_t)products[i].quantity * products[i].price);
  }
  Serial.print(F("TOTAL ITEMS     : "));
  Serial.println(itemCount());
  Serial.print(F("SUBTOTAL        : Rs"));
  Serial.println(cartSubtotal());
  Serial.print(F("DISCOUNT        : "));
  Serial.print((cartSubtotal() >= MIN_DISCOUNT_SUBTOTAL_RS) ? DISCOUNT_PERCENT : 0);
  Serial.print(F("% = Rs"));
  Serial.println(discountAmount());
  Serial.print(F("GRAND TOTAL     : Rs"));
  Serial.println(amountPayable());
  Serial.print(F("BUDGET LIMIT    : Rs"));
  Serial.println(budgetLimitRs);
  Serial.println(F("STATUS          : CHECKOUT COMPLETE"));
  Serial.println(F("==================================="));
  Serial.println(F("Bill locked: ADD/REMOVE browse LCD receipt; RESET starts new cart."));
}

// -------------------- CART ACTIONS --------------------
void resetCart() {
  // If an already-empty cart is reset, do not consume EEPROM write cycles.
  const bool cartChanged = billFinalised || (selectedProduct != -1) || (itemCount() != 0);
  resetAwaitingSecondPress = false;
  billFinalised = false;
  receiptPage = 0;
  selectedProduct = -1;
  for (byte i = 0; i < PRODUCT_COUNT; i++) products[i].quantity = 0;
  if (cartChanged) saveCart();
  playSound(SOUND_RESET);
  showCart();
  Serial.println(F("CART CLEARED - NEW SESSION"));
}

void finaliseBill() {
  resetAwaitingSecondPress = false;
  if (itemCount() == 0) {
    showTemporary(F("CART IS EMPTY"), F("ADD ITEMS FIRST"), 1200);
    playSound(SOUND_INVALID);
    return;
  }

  billFinalised = true;
  receiptPage = 0;
  saveCart();
  showCart();
  printFinalReceipt();
  playSound(SOUND_FINAL);
}

void addItem() {
  if (selectedProduct < 0) {
    showTemporary(F("SCAN TAG FIRST"), F("THEN PRESS ADD"), 900);
    playSound(SOUND_INVALID);
    return;
  }

  Product &p = products[selectedProduct];
  if (p.quantity >= MAX_QUANTITY_PER_PRODUCT) {
    showTemporary(F("MAX QUANTITY"), F("NOT ADDED"), 1000);
    playSound(SOUND_INVALID);
    return;
  }

  const uint32_t oldSubtotal = cartSubtotal();
  const uint32_t newSubtotal = oldSubtotal + p.price;
  if (newSubtotal > budgetLimitRs) {
    // Budget uses the PRE-DISCOUNT subtotal, so it cannot be bypassed
    // by an estimated checkout discount.
    showTemporary(F("BUDGET LIMIT!"), F("ITEM NOT ADDED"), 1400);
    playSound(SOUND_LIMIT);
    Serial.print(F("BUDGET REJECTED: "));
    Serial.print(p.name);
    Serial.print(F("; proposed Rs"));
    Serial.print(newSubtotal);
    Serial.print(F(" exceeds Rs"));
    Serial.println(budgetLimitRs);
    return;
  }

  p.quantity++;
  saveCart();
  Serial.print(F("ADDED: "));
  Serial.println(p.name);
  printCartStatus();

  // Warn on CROSSING 80%, instead of repeating a warning on every ADD.
  const uint32_t warningThreshold = (uint32_t)budgetLimitRs * 80UL / 100UL;
  if (oldSubtotal < warningThreshold && newSubtotal >= warningThreshold) {
    showTemporary(F("NEAR BUDGET"), F("CHECK TOTAL"), 850);
    playSound(SOUND_NEAR_BUDGET);
  } else {
    showCart();
    playSound(SOUND_ADD);
  }
}

void removeItem() {
  if (selectedProduct < 0) {
    showTemporary(F("SCAN TAG FIRST"), F("THEN REMOVE"), 900);
    playSound(SOUND_INVALID);
    return;
  }
  Product &p = products[selectedProduct];
  if (p.quantity == 0) {
    showTemporary(F("QUANTITY ZERO"), F("NOTHING TO REMOVE"), 900);
    playSound(SOUND_INVALID);
    return;
  }

  p.quantity--;
  saveCart();
  showCart();
  playSound(SOUND_REMOVE);
  Serial.print(F("REMOVED: "));
  Serial.println(p.name);
  printCartStatus();
}

// RESET is actioned on RELEASE, allowing a two-second hold to open
// budget settings without accidentally clearing the cart.
void handleResetRelease() {
  if (resetLongPressHandled) return;

  if (budgetEditMode) {
    saveBudgetEditor();
    return;
  }
  if (billFinalised) {
    resetCart();
    return;
  }

  if (resetAwaitingSecondPress &&
      millis() - firstResetPressMs <= DOUBLE_RESET_MS) {
    finaliseBill();
  } else {
    resetAwaitingSecondPress = true;
    firstResetPressMs = millis();
    lcd.clear();
    lcd.print(F("RESET AGAIN?"));
    lcd.setCursor(0, 1);
    lcd.print(F("2 TAPS = BILL"));
    Serial.println(F("RESET: tap again within 650ms for FINAL BILL."));
  }
}

void handleButton(byte button) {
  if (budgetEditMode) {
    if (button == 0) changeBudget(true);
    if (button == 1) changeBudget(false);
    return;
  }

  if (billFinalised) {
    if (button == 0) receiptPage = (receiptPage + 1) % RECEIPT_PAGES;
    if (button == 1) receiptPage = (receiptPage + RECEIPT_PAGES - 1) % RECEIPT_PAGES;
    showCart();
    playSound(SOUND_SCAN);
    Serial.println(F("RECEIPT BROWSE ONLY: cart quantities locked."));
    return;
  }

  // ADD/REMOVE cancels a first pending RESET without clearing anything.
  if (resetAwaitingSecondPress) resetAwaitingSecondPress = false;

  if (button == 0) addItem();
  if (button == 1) removeItem();
}

void checkButtons() {
  const unsigned long now = millis();
  for (byte i = 0; i < 3; i++) {
    const byte reading = digitalRead(buttonPins[i]);
    if (reading != lastReading[i]) lastChangeMs[i] = now;

    if (now - lastChangeMs[i] > DEBOUNCE_MS) {
      if (reading != stableState[i]) {
        stableState[i] = reading;
        if (i == 2) {
          if (stableState[i] == LOW) {
            resetPressStartedMs = now;
            resetLongPressHandled = false;
          } else {
            handleResetRelease();
          }
        } else if (stableState[i] == LOW) {
          handleButton(i);
        }
      }
    }
    lastReading[i] = reading;
  }

  if (stableState[2] == LOW && !resetLongPressHandled &&
      now - resetPressStartedMs >= HOLD_RESET_MS) {
    resetLongPressHandled = true;
    if (!budgetEditMode) enterBudgetEditor();
  }
}

void finishPendingSingleReset() {
  // Do not clear while RESET is held; it might be a long hold.
  if (resetAwaitingSecondPress && stableState[2] != LOW &&
      millis() - firstResetPressMs > DOUBLE_RESET_MS) {
    resetCart();
  }
}

// -------------------- RFID TAG READING --------------------
bool matchesUID(const Product &p) {
  if (rfid.uid.size != 4) return false;
  for (byte i = 0; i < 4; i++) {
    if (rfid.uid.uidByte[i] != p.uid[i]) return false;
  }
  return true;
}

void scanRFID() {
  if (billFinalised || resetAwaitingSecondPress || budgetEditMode) return;
  if (!rfid.PICC_IsNewCardPresent()) return;
  if (!rfid.PICC_ReadCardSerial()) return;

  int8_t found = -1;
  for (byte i = 0; i < PRODUCT_COUNT; i++) {
    if (matchesUID(products[i])) {
      found = i;
      break;
    }
  }

  if (found >= 0) {
    if (selectedProduct != found) {
      selectedProduct = found;
      saveCart();
    }
    showCart();
    playSound(SOUND_SCAN);
    Serial.print(F("SCANNED: "));
    Serial.print(products[found].name);
    Serial.print(F(" (Rs"));
    Serial.print(products[found].price);
    Serial.println(F(")"));
  } else {
    // Forget selection, but persist only when its value actually changes.
    // Repeated unknown scans should not repeatedly invalidate EEPROM slots.
    if (selectedProduct != -1) {
      selectedProduct = -1;
      saveCart();
    }
    showTemporary(F("UNKNOWN PRODUCT"), F("NOT REGISTERED"), 1100);
    playSound(SOUND_INVALID);
    Serial.println(F("UNKNOWN RFID TAG - NO ITEM ADDED"));
  }
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

// -------------------- MAIN --------------------
void setup() {
  Serial.begin(9600);
  for (byte i = 0; i < 3; i++) pinMode(buttonPins[i], INPUT_PULLUP);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);
  lcd.begin(16, 2);
  lcd.print(F("SMART CART 2.2"));
  lcd.setCursor(0, 1);
  lcd.print(F("STARTING..."));

  SPI.begin();
  rfid.PCD_Init();
  delay(150);

  const bool recovered = restoreCart();
  const bool budgetRecovered = restoreBudget();
  Serial.println(F("=== SMART SHOPPING CART 2.2 ==="));
  Serial.println(F("RFID card: Noodles Rs40; RFID tag: Pencil Pouch Rs100"));
  Serial.print(F("Hard budget (pre-discount): Rs"));
  Serial.println(budgetLimitRs);
  Serial.println(budgetRecovered ? F("BUDGET: RESTORED FROM EEPROM") : F("BUDGET: DEFAULT Rs500"));
  Serial.println(F("HOLD RESET 2s: SET BUDGET; ADD/REMOVE +/-Rs50; RESET: SAVE."));
  Serial.print(F("Checkout discount: "));
  Serial.print(DISCOUNT_PERCENT);
  Serial.print(F("% when subtotal >= Rs"));
  Serial.println(MIN_DISCOUNT_SUBTOTAL_RS);
  Serial.println(F("RESET short once=clear; twice quickly=checkout; hold 2s=budget settings."));

  if (recovered) {
    Serial.println(F("EEPROM: PREVIOUS CART RESTORED"));
    printCartStatus();
    if (billFinalised) printFinalReceipt();
    showTemporary(F("CART RECOVERED"), F("FROM EEPROM"), 1200);
  } else {
    Serial.println(F("EEPROM: NO VALID SAVE - STARTING EMPTY CART"));
    showCart();
  }
}

void loop() {
  checkButtons();
  finishPendingSingleReset();
  scanRFID();
  updateBuzzer();
  updateTemporary();
}
