cmake_minimum_required(VERSION 3.5)

project(TestOpenAi2 LANGUAGES CXX)

# Option to run real contract tests (requires API key)
# Option to run real contract tests (requires API key)
option(DO_REAL_TESTS "Run real OpenAI contract tests" OFF)
option(OPENAI2_UNIT_TESTS "Extra methods for open AI tests" ON)

if(DO_REAL_TESTS)
    add_definitions(-DDO_REAL_TESTS=1)
    if(DEFINED OPEN_AI_API_KEY)
        add_definitions(-DOPEN_AI_API_KEY="${OPEN_AI_API_KEY}")
        message(STATUS "DO_REAL_TESTS is ON. API Key injected.")
    else()
        message(WARNING "DO_REAL_TESTS is ON but OPEN_AI_API_KEY is NOT defined. Tests may fail to compile or run.")
    endif()
else()
    message(STATUS "DO_REAL_TESTS is OFF. Contract tests will be skipped.")
endif()

if(DO_REAL_TESTS)
    add_definitions(-DOPENAI2_UNIT_TESTS=1)
endif()

enable_testing()

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Network Test Gui)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Network Test Gui Widgets)
find_package(QCoro6 REQUIRED COMPONENTS Core)

set(CMAKE_INCLUDE_CURRENT_DIR ON)

set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(../common.cmake)

if(NOT DEFINED OPEN_AI_API_KEY)
    set(OPEN_AI_API_KEY "TODO" CACHE STRING "The open AI api key")
endif()
if(OPEN_AI_API_KEY STREQUAL "TODO")
    message(FATAL_ERROR "Variable OPEN_AI_API_KEY is not defined.")
else()
    add_definitions(-DOPEN_AI_API_KEY="${OPEN_AI_API_KEY}")
endif()

add_executable(AmazonTemplate3Tests tst_testopenai2.cpp)

target_link_libraries(AmazonTemplate3Tests PRIVATE AmazonTemplate3Lib_Tests)
target_include_directories(AmazonTemplate3Tests PRIVATE ../AmazonTemplate3Lib)
target_include_directories(AmazonTemplate3Tests PRIVATE ../../common/openai/)

add_test(NAME AmazonTemplate3Tests COMMAND AmazonTemplate3Tests)

target_link_libraries(AmazonTemplate3Tests PRIVATE
    Qt${QT_VERSION_MAJOR}::Test
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::Gui
    QCoro6::Core)

add_executable(AttributesMandatoryTableTests tst_attributesmandatorytable.cpp)

target_link_libraries(AttributesMandatoryTableTests PRIVATE AmazonTemplate3Lib_Tests)
target_include_directories(AttributesMandatoryTableTests PRIVATE ../AmazonTemplate3Lib)
target_include_directories(AttributesMandatoryTableTests PRIVATE ../../common/openai/)

add_test(NAME AttributesMandatoryTableTests COMMAND AttributesMandatoryTableTests)

target_link_libraries(AttributesMandatoryTableTests PRIVATE
    Qt${QT_VERSION_MAJOR}::Test
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::Gui
    QCoro6::Core)
add_executable(AttributeValueReplacedTableTests tst_attributevaluereplacedtable.cpp)
target_link_libraries(AttributeValueReplacedTableTests PRIVATE AmazonTemplate3Lib_Tests)
target_include_directories(AttributeValueReplacedTableTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME AttributeValueReplacedTableTests COMMAND AttributeValueReplacedTableTests)
target_link_libraries(AttributeValueReplacedTableTests PRIVATE Qt${QT_VERSION_MAJOR}::Test Qt${QT_VERSION_MAJOR}::Core)

add_executable(FillerSizeTests tst_fillersize.cpp)
target_link_libraries(FillerSizeTests PRIVATE AmazonTemplate3Lib_Tests)
target_include_directories(FillerSizeTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME FillerSizeTests COMMAND FillerSizeTests)
target_link_libraries(FillerSizeTests PRIVATE Qt${QT_VERSION_MAJOR}::Test Qt${QT_VERSION_MAJOR}::Core QCoro6::Core)

add_executable(FillerTitleTests tst_fillertitle.cpp)
target_link_libraries(FillerTitleTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test)
target_include_directories(FillerTitleTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME FillerTitleTests COMMAND FillerTitleTests)
set_tests_properties(FillerTitleTests PROPERTIES TIMEOUT 15)

add_executable(FillerTextTests tst_fillertext.cpp)
target_link_libraries(FillerTextTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test QCoro6::Core)
target_include_directories(FillerTextTests PRIVATE ../AmazonTemplate3Lib ../../common/openai/)
add_test(NAME FillerTextTests COMMAND FillerTextTests)
set_tests_properties(FillerTextTests PROPERTIES TIMEOUT 15)



add_executable(AttributeFlagsTableTests tst_attributeflagstable.cpp)
target_link_libraries(AttributeFlagsTableTests PRIVATE AmazonTemplate3Lib Qt6::Test)

add_executable(AttributeEquivalentTableTests tst_attributeequivalenttable.cpp)
target_link_libraries(AttributeEquivalentTableTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test)
target_include_directories(AttributeEquivalentTableTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME AttributeEquivalentTableTests COMMAND AttributeEquivalentTableTests)

add_executable(TemplateFillerTests tst_templatefiller.cpp)
target_link_libraries(TemplateFillerTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test)
target_include_directories(TemplateFillerTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME TemplateFillerTests COMMAND TemplateFillerTests)

add_executable(TreeSizingAsinsTests tst_tree_sizing_asins.cpp)
target_link_libraries(TreeSizingAsinsTests PRIVATE AmazonTemplate3Lib_Tests)
target_include_directories(TreeSizingAsinsTests PRIVATE ../AmazonTemplate3Lib)
target_include_directories(TreeSizingAsinsTests PRIVATE ../../common/openai/)
target_link_libraries(TreeSizingAsinsTests PRIVATE
    Qt${QT_VERSION_MAJOR}::Test
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::Core
    QCoro6::Core)
add_test(NAME TreeSizingAsinsTests COMMAND TreeSizingAsinsTests)

add_executable(BrokenChildTableTests tst_brokenchildtable.cpp)
target_link_libraries(BrokenChildTableTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test)
target_include_directories(BrokenChildTableTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME BrokenChildTableTests COMMAND BrokenChildTableTests)

add_executable(TableReviewsTests tst_tablereviews.cpp)
target_link_libraries(TableReviewsTests PRIVATE AmazonTemplate3Lib_Tests)
target_include_directories(TableReviewsTests PRIVATE ../AmazonTemplate3Lib)
target_link_libraries(TableReviewsTests PRIVATE Qt${QT_VERSION_MAJOR}::Test Qt${QT_VERSION_MAJOR}::Core Qt${QT_VERSION_MAJOR}::Gui)
add_test(NAME TableReviewsTests COMMAND TableReviewsTests)

# Pure pricing-parser tests: no network calls or application startup.
add_executable(AmazonPricingApiTests tst_amazonpricingapi.cpp)
target_link_libraries(AmazonPricingApiTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test)
target_include_directories(AmazonPricingApiTests PRIVATE ../AmazonTemplate3Lib)
add_test(NAME AmazonPricingApiTests COMMAND AmazonPricingApiTests)

option(DO_REAL_AMAZON_TESTS "Run real Amazon SP-API contract tests" OFF)
if(DO_REAL_AMAZON_TESTS)
    target_compile_definitions(TreeSizingAsinsTests PRIVATE DO_REAL_AMAZON_TESTS=1)
endif()

add_executable(PricingEditorTests tst_pricingeditor.cpp
    ../AmazonTemplate3/gui/panes/CatalogFilterWidget.h
    ../AmazonTemplate3/gui/panes/CatalogFilterWidget.cpp
    ../AmazonTemplate3/gui/panes/PanePricing.cpp
    ../AmazonTemplate3/gui/panes/ProductTypeSelector.h
    ../AmazonTemplate3/gui/panes/PanePricing.h
    ../AmazonTemplate3/gui/panes/PanePricing.ui
    ../AmazonTemplate3/gui/panes/TableCurrencyRates.cpp
    ../AmazonTemplate3/gui/panes/ProgressDialog.cpp
    ../AmazonTemplate3/SettingsTable.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(PricingEditorTests PRIVATE ../AmazonTemplate3 ../AmazonTemplate3Lib ../../common)
target_link_libraries(PricingEditorTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets)
add_test(NAME PricingEditorTests COMMAND PricingEditorTests)
set_tests_properties(PricingEditorTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

add_executable(PricingRetrievalTests tst_pricingretrieval.cpp)
target_include_directories(PricingRetrievalTests PRIVATE ../AmazonTemplate3 ../AmazonTemplate3Lib)
target_link_libraries(PricingRetrievalTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets)
add_test(NAME PricingRetrievalTests COMMAND PricingRetrievalTests)
set_tests_properties(PricingRetrievalTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 15)

# Store category placement tests exercise the real pane with an offline catalog.
add_executable(StoreTests tst_store.cpp
    ../AmazonTemplate3/gui/panes/PaneStore.cpp
    ../AmazonTemplate3/gui/panes/PaneStore.h
    ../AmazonTemplate3/gui/panes/PaneStore.ui
    ../AmazonTemplate3/gui/DialogGenStorefrontImage.cpp
    ../AmazonTemplate3/gui/DialogGenStorefrontImage.h
    ../AmazonTemplate3/SettingsTable.cpp
    ../../common/aicli/AbstractCli.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(StoreTests PRIVATE ../AmazonTemplate3 ../AmazonTemplate3Lib
    ../../common ../../common/aicli)
target_link_libraries(StoreTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets)
add_test(NAME StoreTests COMMAND StoreTests)
set_tests_properties(StoreTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(TableMarketplaceProductsTests tst_tablemarketplaceproducts.cpp)
target_include_directories(TableMarketplaceProductsTests PRIVATE ../AmazonTemplate3Lib)
target_link_libraries(TableMarketplaceProductsTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Network QCoro6::Core)
add_test(NAME TableMarketplaceProductsTests COMMAND TableMarketplaceProductsTests)
set_tests_properties(TableMarketplaceProductsTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 15)

add_executable(SalesTests tst_sales.cpp
    ../AmazonTemplate3/gui/panes/PaneSales.h
    ../AmazonTemplate3/gui/panes/PaneSales.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(SalesTests PRIVATE ../AmazonTemplate3 ../AmazonTemplate3Lib ../../common)
target_link_libraries(SalesTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets)
add_test(NAME SalesTests COMMAND SalesTests)
set_tests_properties(SalesTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(GsprManufacturerStoreTests tst_gspr_manufacturer_store.cpp)
target_include_directories(GsprManufacturerStoreTests PRIVATE ../AmazonTemplate3Lib)
target_link_libraries(GsprManufacturerStoreTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test)
add_test(NAME GsprManufacturerStoreTests COMMAND GsprManufacturerStoreTests)
set_tests_properties(GsprManufacturerStoreTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 10)

add_executable(APlusBatchRefresherTests tst_aplusbatchrefresher.cpp)
target_include_directories(APlusBatchRefresherTests PRIVATE ../AmazonTemplate3Lib)
target_link_libraries(APlusBatchRefresherTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME APlusBatchRefresherTests COMMAND APlusBatchRefresherTests)
set_tests_properties(APlusBatchRefresherTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(ProductSuggestionTests tst_productsuggestions.cpp
    ../AmazonTemplate3/gui/DialogSuggestProducts.h
    ../AmazonTemplate3/gui/DialogSuggestProducts.cpp
    ../AmazonTemplate3/gui/panes/PaneMarketplaces.h
    ../AmazonTemplate3/gui/panes/PaneMarketplaces.cpp
    ../AmazonTemplate3/gui/panes/PaneMarketplaces.ui
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(ProductSuggestionTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3/gui
    ../AmazonTemplate3/gui/panes
    ../AmazonTemplate3Lib
    ../AmazonTemplate3Lib/marketplaces
    ../../common)
target_link_libraries(ProductSuggestionTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME ProductSuggestionTests COMMAND ProductSuggestionTests)
set_tests_properties(ProductSuggestionTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(GenTemplateCliTests tst_gentemplatecli.cpp
    ../AmazonTemplate3/CliTemplateTransport.h
    ../AmazonTemplate3/CliTemplateTransport.cpp
    ../AmazonTemplate3/SettingsTable.h
    ../AmazonTemplate3/SettingsTable.cpp
    ../AmazonTemplate3/gui/panes/PaneGenTemplate.h
    ../AmazonTemplate3/gui/panes/PaneGenTemplate.cpp
    ../AmazonTemplate3/gui/panes/PaneGenTemplate.ui
    ../AmazonTemplate3/gui/DialogAttributes.h
    ../AmazonTemplate3/gui/DialogAttributes.cpp
    ../AmazonTemplate3/gui/DialogAttributes.ui
    ../AmazonTemplate3/gui/DialogAddPossibleValues.h
    ../AmazonTemplate3/gui/DialogAddPossibleValues.cpp
    ../AmazonTemplate3/gui/DialogAddPossibleValues.ui
    ../AmazonTemplate3/gui/DialogAddValueToReplace.h
    ../AmazonTemplate3/gui/DialogAddValueToReplace.cpp
    ../AmazonTemplate3/gui/DialogAddValueToReplace.ui
    ../AmazonTemplate3/gui/DialogExtractInfos.h
    ../AmazonTemplate3/gui/DialogExtractInfos.cpp
    ../AmazonTemplate3/gui/DialogExtractInfos.ui
    ../AmazonTemplate3/gui/DialogValidateMandatory.h
    ../AmazonTemplate3/gui/DialogValidateMandatory.cpp
    ../AmazonTemplate3/gui/DialogValidateMandatory.ui
    ../AmazonTemplate3/gui/DialogSuggestEquivalent.h
    ../AmazonTemplate3/gui/DialogSuggestEquivalent.cpp
    ../AmazonTemplate3/gui/ComboBoxColumnDelegate.h
    ../AmazonTemplate3/gui/ComboBoxColumnDelegate.cpp
    ../AmazonTemplate3Lib/FileModelSources.h
    ../AmazonTemplate3Lib/FileModelSources.cpp
    ../AmazonTemplate3Lib/FileModelToFill.h
    ../AmazonTemplate3Lib/FileModelToFill.cpp
    ../AmazonTemplate3Lib/TableInfoExtractor.h
    ../AmazonTemplate3Lib/TableInfoExtractor.cpp
    ../../common/aicli/AbstractCli.h
    ../../common/aicli/AbstractCli.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.h
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(GenTemplateCliTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3/gui
    ../AmazonTemplate3/gui/panes
    ../AmazonTemplate3Lib
    ../../common
    ../../common/openai
    ../../common/aicli)
target_link_libraries(GenTemplateCliTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME GenTemplateCliTests COMMAND GenTemplateCliTests)
set_tests_properties(GenTemplateCliTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(ImageHostUploaderTests tst_imagehostuploader.cpp
    ../AmazonTemplate3/SettingsTable.h
    ../AmazonTemplate3/SettingsTable.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.h
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(ImageHostUploaderTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3Lib
    ../../common)
target_link_libraries(ImageHostUploaderTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME ImageHostUploaderTests COMMAND ImageHostUploaderTests)
set_tests_properties(ImageHostUploaderTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(AmzFbmOfferTests tst_amzfbmoffer.cpp
    ../AmazonTemplate3/gui/panes/CatalogFilterWidget.h
    ../AmazonTemplate3/gui/panes/CatalogFilterWidget.cpp
    ../AmazonTemplate3/gui/panes/ProductTypeSelector.h
    ../AmazonTemplate3/gui/panes/PaneAmzFbmOffer.h
    ../AmazonTemplate3/gui/panes/PaneAmzFbmOffer.cpp
    ../AmazonTemplate3/gui/panes/DialogConfirmFbmSync.h
    ../AmazonTemplate3/gui/panes/DialogConfirmFbmSync.cpp
    ../AmazonTemplate3/gui/panes/TableCurrencyRates.h
    ../AmazonTemplate3/gui/panes/TableCurrencyRates.cpp
    ../AmazonTemplate3/gui/panes/ProgressDialog.h
    ../AmazonTemplate3/gui/panes/ProgressDialog.cpp
    ../AmazonTemplate3/SettingsTable.h
    ../AmazonTemplate3/SettingsTable.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.h
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(AmzFbmOfferTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3/gui/panes
    ../AmazonTemplate3Lib
    ../../common)
target_link_libraries(AmzFbmOfferTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME AmzFbmOfferTests COMMAND AmzFbmOfferTests)
set_tests_properties(AmzFbmOfferTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(TemuCreateProductDialogTests tst_temucreateproductdialog.cpp
    ../AmazonTemplate3/gui/DialogTemuCreateProduct.h
    ../AmazonTemplate3/gui/DialogTemuCreateProduct.cpp
    ../AmazonTemplate3/gui/DialogKeywordTemplates.h
    ../AmazonTemplate3/gui/DialogKeywordTemplates.cpp
    ../AmazonTemplate3/TemuStoreModel.h
    ../AmazonTemplate3/TemuStoreModel.cpp
    ../../common/aicli/AbstractCli.h
    ../../common/aicli/AbstractCli.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.h
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(TemuCreateProductDialogTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3/gui
    ../AmazonTemplate3Lib
    ../../common
    ../../common/aicli)
target_link_libraries(TemuCreateProductDialogTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME TemuCreateProductDialogTests COMMAND TemuCreateProductDialogTests)
set_tests_properties(TemuCreateProductDialogTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 30)

add_executable(PaneSettingsTests tst_panesettings.cpp
    ../AmazonTemplate3/gui/panes/PaneSettings.h
    ../AmazonTemplate3/gui/panes/PaneSettings.cpp
    ../AmazonTemplate3/gui/panes/PaneSettings.ui
    ../AmazonTemplate3/SettingsTable.h
    ../AmazonTemplate3/SettingsTable.cpp
    ../AmazonTemplate3/TemuStoreModel.h
    ../AmazonTemplate3/TemuStoreModel.cpp
    ../../common/aicli/AbstractCli.h
    ../../common/aicli/AbstractCli.cpp
    ../../common/workingdirectory/WorkingDirectoryManager.h
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(PaneSettingsTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3/gui/panes
    ../AmazonTemplate3Lib
    ../../common
    ../../common/openai
    ../../common/aicli)
target_link_libraries(PaneSettingsTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME PaneSettingsTests COMMAND PaneSettingsTests)
set_tests_properties(PaneSettingsTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;DBUS_SESSION_BUS_ADDRESS=disabled:" TIMEOUT 15)

add_executable(OrderFulfillmentTests tst_orderfulfillment.cpp
    ../AmazonTemplate3/gui/DialogSuggestProducts.h
    ../AmazonTemplate3/gui/DialogSuggestProducts.cpp
    ../AmazonTemplate3/gui/panes/PaneMarketplaces.h
    ../AmazonTemplate3/gui/panes/PaneMarketplaces.cpp
    ../AmazonTemplate3/gui/panes/PaneMarketplaces.ui
    ../../common/workingdirectory/WorkingDirectoryManager.cpp)
target_include_directories(OrderFulfillmentTests PRIVATE
    ../AmazonTemplate3
    ../AmazonTemplate3/gui
    ../AmazonTemplate3/gui/panes
    ../AmazonTemplate3Lib
    ../AmazonTemplate3Lib/marketplaces
    ../../common)
target_link_libraries(OrderFulfillmentTests PRIVATE AmazonTemplate3Lib_Tests Qt6::Test Qt6::Widgets Qt6::Network QCoro6::Core)
add_test(NAME OrderFulfillmentTests COMMAND OrderFulfillmentTests)
set_tests_properties(OrderFulfillmentTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;DBUS_SESSION_BUS_ADDRESS=disabled:" TIMEOUT 30)



