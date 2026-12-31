// This is the source code of AyuGram for Desktop.
//
// We do not and cannot prevent the use of our code,
// but be respectful and credit the original author.
//
// Copyright @Radolyn, 2026
#include "ayu/ui/settings/settings_general.h"

#include "api/api_transcribes.h"
#include "lang_auto.h"
#include "ayu/ui/boxes/edit_mark_box.h"
#include "ayu/ui/settings/ayu_builder.h"
#include "ayu/ui/settings/settings_ayu_utils.h"
#include "ayu/ui/settings/settings_main.h"
#include "ayu/ayu_settings.h"
#include "base/platform/base_platform_info.h"
#include "core/application.h"
#include "lang/lang_text_entity.h"
#include "platform/platform_translate_provider.h"
#include "settings/settings_builder.h"
#include "settings/settings_common.h"
#include "ui/boxes/single_choice_box.h"
#include "ui/toast/toast.h"
#include "ui/widgets/buttons.h"
#include "ui/wrap/vertical_layout.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"

#include "styles/style_menu_icons.h"
#include "styles/style_settings.h"

namespace Settings {

using namespace Builder;
using namespace AyuBuilder;

namespace {

constexpr auto kNativeTranslateAboutDuration = 6 * crl::time(1000);

void BuildTranslator(SectionBuilder &builder, AyuSectionBuilder &ayu) {
	builder.addSubsectionTitle(tr::lng_context_translate());

	const auto settings = &AyuSettings::getInstance();

	const auto options = std::vector{
		std::pair(TranslationProvider::Telegram, u"Telegram"_q),
		std::pair(TranslationProvider::Google, u"Google"_q),
		std::pair(TranslationProvider::Yandex, u"Yandex"_q),
		std::pair(TranslationProvider::Microsoft, u"Microsoft"_q),
	};
	const auto nativeAvailable = Platform::IsTranslateProviderAvailable();
	auto availableOptions = options;
	if (nativeAvailable) {
		availableOptions.push_back(std::pair(
			TranslationProvider::Native,
			[] {
				if constexpr (Platform::IsMac()) {
					return u"macOS"_q;
				} else if constexpr (Platform::IsWindows()) {
					return u"Windows"_q;
				} else {
					return u"Linux"_q;
				}
			}()));
	}
	auto optionLabels = std::vector<QString>();
	optionLabels.reserve(availableOptions.size());
	for (const auto &option : availableOptions) {
		optionLabels.push_back(option.second);
	}

	const auto getIndex = [=](TranslationProvider val) {
		const auto i = ranges::find(
			availableOptions,
			val,
			&std::pair<TranslationProvider, QString>::first);
		return (i != end(availableOptions))
			? int(i - begin(availableOptions))
			: 0;
	};

	auto currentVal = AyuSettings::getInstance().translationProviderValue()
		| rpl::map(getIndex)
		| rpl::map([=](int val) { return availableOptions[val].second; });

	const auto controller = builder.controller();
	const auto button = builder.addButton({
		.id = u"ayu/translationProvider"_q,
		.title = tr::ayu_TranslationProvider(),
		.st = &st::settingsButtonNoIcon,
		.label = std::move(currentVal),
		.onClick = [=] {
			controller->show(Box([=](not_null<Ui::GenericBox*> box) {
				const auto save = [=](int index) {
					const auto option = availableOptions[index].first;
					AyuSettings::getInstance().setTranslationProvider(option);

					if constexpr (Platform::IsMac()) {
						if (option == TranslationProvider::Native) {
							controller->showToast(Ui::Toast::Config{
								.text = tr::lng_translate_settings_use_platform_mac_about(
									tr::now,
									tr::rich),
								.duration = kNativeTranslateAboutDuration,
							});
						}
					}
				};
				SingleChoiceBox(box, {
					.title = tr::ayu_TranslationProvider(),
					.options = optionLabels,
					.initialSelection = getIndex(
							settings->translationProvider()),
					.callback = save,
				});
			}));
		},
	});
	if (button) {
		ayu.addBetaBadge(button);
	}
}

void BuildAITranscribe(SectionBuilder &builder, AyuSectionBuilder &ayu) {
	const auto controller = builder.controller();
	const auto settings = &AyuSettings::getInstance();

	builder.addSubsectionTitle(rpl::single(u"Voice Transcription"_q));

	ayu.addSettingToggle({
		.id = u"ayu/aiTranscribeEnabled"_q,
		.title = rpl::single(u"Transcribe Voice Messages with AI"_q),
		.getter = &AyuSettings::aiTranscribeEnabled,
		.setter = &AyuSettings::setAiTranscribeEnabled,
	});

	builder.scope([&] {
		const auto options = std::vector{
			std::pair(AiTranscribeProvider::OpenAI, u"OpenAI"_q),
			std::pair(AiTranscribeProvider::Groq, u"Groq"_q),
			std::pair(AiTranscribeProvider::Gemini, u"Google Gemini"_q),
			std::pair(AiTranscribeProvider::Custom, u"Custom"_q),
		};
		auto optionLabels = std::vector<QString>();
		optionLabels.reserve(options.size());
		for (const auto &option : options) {
			optionLabels.push_back(option.second);
		}
		const auto getIndex = [=](AiTranscribeProvider val) {
			const auto i = ranges::find(
				options,
				val,
				&std::pair<AiTranscribeProvider, QString>::first);
			return (i != end(options))
				? int(i - begin(options))
				: 0;
		};

		auto currentProvider = settings->aiTranscribeProviderValue()
			| rpl::map([=](AiTranscribeProvider val) {
				return options[getIndex(val)].second;
			});

		builder.addButton({
			.id = u"ayu/aiTranscribeProvider"_q,
			.title = rpl::single(u"AI Provider"_q),
			.st = &st::settingsButtonNoIcon,
			.label = std::move(currentProvider),
			.onClick = [=] {
				controller->show(Box([=](not_null<Ui::GenericBox*> box) {
					const auto save = [=](int index) {
						settings->setAiTranscribeProvider(
							options[index].first);
					};
					SingleChoiceBox(box, {
						.title = rpl::single(u"AI Provider"_q),
						.options = optionLabels,
						.initialSelection = getIndex(
								settings->aiTranscribeProvider()),
						.callback = save,
					});
				}));
			},
		});

		builder.addButton({
			.id = u"ayu/aiTranscribeApiKey"_q,
			.title = rpl::single(u"API Key"_q),
			.st = &st::settingsButtonNoIcon,
			.label = settings->aiTranscribeApiKeyValue(
			) | rpl::map([](const QString &value) {
				return value.isEmpty()
					? u"Not set"_q
					: u"••••••••••"_q;
			}),
			.onClick = [=] {
				controller->show(Box<EditMarkBox>(
					rpl::single(u"API Key"_q),
					settings->aiTranscribeApiKey(),
					QString(),
					[=](const QString &value) {
						settings->setAiTranscribeApiKey(value);
					}));
			},
		});

		builder.addButton({
			.id = u"ayu/aiTranscribeModel"_q,
			.title = rpl::single(u"Model"_q),
			.st = &st::settingsButtonNoIcon,
			.label = rpl::combine(
				settings->aiTranscribeModelValue(),
				settings->aiTranscribeProviderValue()
			) | rpl::map([](const QString &model, AiTranscribeProvider provider) {
				return model.isEmpty()
					? Ayu::AITranscribe::DefaultModel(int(provider))
					: model;
			}),
			.onClick = [=] {
				controller->show(Box<EditMarkBox>(
						rpl::single(u"Model"_q),
					settings->aiTranscribeModel(),
					Ayu::AITranscribe::DefaultModel(
							int(settings->aiTranscribeProvider())),
					[=](const QString &value) {
						settings->setAiTranscribeModel(value);
					}));
			},
		});

		builder.addButton({
			.id = u"ayu/aiTranscribeBaseUrl"_q,
			.title = rpl::single(u"Custom API URL"_q),
			.st = &st::settingsButtonNoIcon,
			.label = settings->aiTranscribeBaseUrlValue(),
			.shown = settings->aiTranscribeProviderValue(
			) | rpl::map([](AiTranscribeProvider provider) {
				return (provider == AiTranscribeProvider::Custom);
			}),
			.onClick = [=] {
				controller->show(Box<EditMarkBox>(
						rpl::single(u"Custom API URL"_q),
					settings->aiTranscribeBaseUrl(),
					QString(),
					[=](const QString &value) {
						settings->setAiTranscribeBaseUrl(value);
					}));
			},
		});

		builder.addButton({
			.id = u"ayu/aiTranscribeLanguage"_q,
			.title = rpl::single(u"Audio Language"_q),
			.st = &st::settingsButtonNoIcon,
			.label = settings->aiTranscribeLanguageValue(),
			.onClick = [=] {
				controller->show(Box<EditMarkBox>(
						rpl::single(u"Audio Language"_q),
					settings->aiTranscribeLanguage(),
					QString(),
					[=](const QString &value) {
						settings->setAiTranscribeLanguage(value);
					}));
			},
		});

		builder.addButton({
			.id = u"ayu/aiTranscribePrompt"_q,
			.title = rpl::single(u"Prompt"_q),
			.st = &st::settingsButtonNoIcon,
			.label = settings->aiTranscribePromptValue(),
			.onClick = [=] {
				controller->show(Box<EditMarkBox>(
						rpl::single(u"Prompt"_q),
					settings->aiTranscribePrompt(),
					QString(),
					[=](const QString &value) {
						settings->setAiTranscribePrompt(value);
					}));
			},
		});
	}, settings->aiTranscribeEnabledValue());

	builder.addSkip();
	builder.addDividerText(rpl::single(
		u"Voice messages and video messages are transcribed by the AI provider of your choice, without a Telegram Premium subscription. The audio file is sent directly to the selected provider."_q));
	builder.addSkip();
}

void BuildShowPeerId(SectionBuilder &builder) {
	const auto settings = &AyuSettings::getInstance();

	const auto options = std::vector{
		tr::ayu_SettingsShowID_Hide(tr::now),
		u"Telegram API"_q,
		u"Bot API"_q,
	};

	auto currentVal = AyuSettings::getInstance().showPeerIdValue()
		| rpl::map([=](PeerIdDisplay val) {
			return OptionAt(options, static_cast<int>(val));
		});

	const auto controller = builder.controller();
	builder.addButton({
		.id = u"ayu/showPeerId"_q,
		.altIds = { u"ayu/showIdAndDc"_q },
		.title = tr::ayu_SettingsShowID(),
		.st = &st::settingsButtonNoIcon,
		.label = std::move(currentVal),
		.onClick = [=] {
			controller->show(Box(
				[=](not_null<Ui::GenericBox*> box) {
					const auto save = [=](int index) {
						AyuSettings::getInstance().setShowPeerId(
							static_cast<PeerIdDisplay>(index));
					};
					SingleChoiceBox(box, {
						.title = tr::ayu_SettingsShowID(),
						.options = options,
						.initialSelection = static_cast<int>(settings->showPeerId()),
						.callback = save,
					});
				}));
		},
	});
}

void BuildQoLToggles(SectionBuilder &builder, AyuSectionBuilder &ayu) {
	const auto settings = &AyuSettings::getInstance();

	BuildTranslator(builder, ayu);
	ayu.addSectionDivider();

	BuildAITranscribe(builder, ayu);

	builder.addSubsectionTitle(tr::ayu_CategoryGeneral());

	const auto controller = builder.controller();
	ayu.addToggle({
		.id = u"ayu/disableStories"_q,
		.altIds = { u"ayu/hideStories"_q },
		.title = tr::ayu_DisableStories(),
		.getter = [=] { return settings->disableStories(); },
		.setter = [=](bool enabled) {
			AyuSettings::getInstance().setDisableStories(enabled);
			ShowRestartPrompt(controller);
		},
	});

	ayu.addSettingToggle({
		.id = u"ayu/disableOpenLinkWarning"_q,
		.title = tr::ayu_DisableOpenLinkWarning(),
		.getter = &AyuSettings::disableOpenLinkWarning,
		.setter = &AyuSettings::setDisableOpenLinkWarning,
	});

	ayu.addCollapsibleToggle({
		.id = u"ayu/similarChannels"_q,
		.title = tr::ayu_DisableSimilarChannels(),
		.checkboxes = {
			NestedEntry{
				tr::ayu_CollapseSimilarChannels(tr::now),
				[] { return AyuSettings::getInstance().collapseSimilarChannels(); },
				[](bool v) { AyuSettings::getInstance().setCollapseSimilarChannels(v); }
			},
			NestedEntry{
				tr::ayu_HideSimilarChannelsTab(tr::now),
			[] { return AyuSettings::getInstance().hideSimilarChannels(); },
				[](bool v) { AyuSettings::getInstance().setHideSimilarChannels(v); }
			}
		},
		.toggledWhenAll = true,
	});

	ayu.addSettingToggle({
		.id = u"ayu/disableNotificationsDelay"_q,
		.title = tr::ayu_DisableNotificationsDelay(),
		.getter = &AyuSettings::disableNotificationsDelay,
		.setter = &AyuSettings::setDisableNotificationsDelay,
	});

	ayu.addSectionDivider();

	const auto zalgoButton = builder.addButton({
		.id = u"ayu/filterZalgo"_q,
		.title = tr::ayu_FilterZalgo(),
		.st = &st::settingsButtonNoIcon,
		.toggled = rpl::single(settings->filterZalgo()),
	});
	if (zalgoButton) {
		zalgoButton->toggledValue(
		) | rpl::filter([=](bool enabled) {
			return (enabled != settings->filterZalgo());
		}) | rpl::on_next([=](bool enabled) {
			AyuSettings::getInstance().setFilterZalgo(enabled);
			ShowRestartPrompt(controller);
		}, zalgoButton->lifetime());
		ayu.addBetaBadge(zalgoButton);
	}

	ayu.addSettingToggle({
		.id = u"ayu/improveLinkPreviews"_q,
		.title = tr::ayu_ImproveLinkPreviews(),
		.getter = &AyuSettings::improveLinkPreviews,
		.setter = &AyuSettings::setImproveLinkPreviews,
	});
	ayu.addCollapsibleToggle({
		.id = u"ayu/confirmations"_q,
		.title = tr::ayu_ConfirmationsTitle(),
		.checkboxes = {
			NestedEntry{
				tr::ayu_StickerConfirmation(tr::now),
				[] { return AyuSettings::getInstance().stickerConfirmation(); },
				[](bool v) { AyuSettings::getInstance().setStickerConfirmation(v); }
			},
			NestedEntry{
				tr::ayu_GIFConfirmation(tr::now),
				[] { return AyuSettings::getInstance().gifConfirmation(); },
				[](bool v) { AyuSettings::getInstance().setGifConfirmation(v); }
			},
			NestedEntry{
				tr::ayu_VoiceConfirmation(tr::now),
				[] { return AyuSettings::getInstance().voiceConfirmation(); },
				[](bool v) { AyuSettings::getInstance().setVoiceConfirmation(v); }
			},
			NestedEntry{
				tr::ayu_RoundConfirmation(tr::now),
				[] { return AyuSettings::getInstance().roundConfirmation(); },
				[](bool v) { AyuSettings::getInstance().setRoundConfirmation(v); }
			}
		},
		.toggledWhenAll = false,
	});
	ayu.addSettingToggle({
		.id = u"ayu/showMessageSeconds"_q,
		.altIds = { u"ayu/formatTimeWithSeconds"_q },
		.title = tr::ayu_SettingsShowMessageSeconds(),
		.getter = &AyuSettings::showMessageSeconds,
		.setter = &AyuSettings::setShowMessageSeconds,
	});

	BuildShowPeerId(builder);

	ayu.addSectionDivider();

	builder.addSubsectionTitle(rpl::single(u"Webview"_q));

	ayu.addSettingToggle({
		.id = u"ayu/spoofWebviewAsAndroid"_q,
		.title = tr::ayu_SettingsSpoofWebviewAsAndroid(),
		.getter = &AyuSettings::spoofWebviewAsAndroid,
		.setter = &AyuSettings::setSpoofWebviewAsAndroid,
	});

	ayu.addCollapsibleToggle({
		.id = u"ayu/biggerWindow"_q,
		.title = tr::ayu_SettingsBiggerWindow(),
		.checkboxes = {
			NestedEntry{
				tr::ayu_SettingsIncreaseWebviewHeight(tr::now),
				[] { return AyuSettings::getInstance().increaseWebviewHeight(); },
				[](bool v) { AyuSettings::getInstance().setIncreaseWebviewHeight(v); }
			},
			NestedEntry{
				tr::ayu_SettingsIncreaseWebviewWidth(tr::now),
				[] { return AyuSettings::getInstance().increaseWebviewWidth(); },
				[](bool v) { AyuSettings::getInstance().setIncreaseWebviewWidth(v); }
			}
		},
		.toggledWhenAll = false,
	});
}

const auto kMeta = BuildHelper({
	.id = AyuGeneral::Id(),
	.parentId = AyuMain::Id(),
	.title = &tr::ayu_CategoryGeneral,
	.icon = &st::menuIconShowAll,
}, [](SectionBuilder &builder) {
	auto ayu = AyuSectionBuilder(builder);

	builder.addSkip();
	BuildQoLToggles(builder, ayu);
	builder.addSkip();
});

} // namespace

rpl::producer<QString> AyuGeneral::title() {
	return tr::ayu_CategoryGeneral();
}

AyuGeneral::AyuGeneral(
		QWidget *parent,
		not_null<Window::SessionController*> controller)
: Section(parent, controller) {
	setupContent();
}

void AyuGeneral::setupContent() {
	const auto content = Ui::CreateChild<Ui::VerticalLayout>(this);
	build(content, kMeta.build);
	Ui::ResizeFitChild(this, content);
}

Type AyuGeneralId() {
	return AyuGeneral::Id();
}

} // namespace Settings
