    void SetFormControlState(LayoutBox& box, FormControlKind kind)
    {
      if (kind == FormControlKind::kNone) {
        return;
      }
      box.form_control = kind;
      box.form_control_checked = box.element->HasAttribute("checked");
      box.form_control_disabled = box.element->HasAttribute("disabled");
    }

    // Lays out a form control as an atomic widget box.  <input>, <textarea> and
    // <select> reach this path; ClassifyFormControl says which widget it is.
    // Geometry follows WHATWG HTML §15.5 Widgets: a text-entry control takes its
    // inline size from `size` with the converting-a-character-width-to-pixels
    // algorithm (§15.5.6), <textarea> from `cols`/`rows` (§15.5.17), <select>
    // from its option labels and display size (§15.5.16), and the remaining
    // widgets from the native metrics in form_control.h.  Returns nullptr for a
    // control that generates no box at all (input[type=hidden]).
    //
    // PARTIALLY IMPLEMENTED (Wave 2): the widget's content -- checkbox tick,
    // radio dot, slider track and thumb, colour swatch, file selector button,
    // drop-down arrow, and a textarea value containing line breaks -- is drawn
    // by the paint layer, which dispatches on LayoutBox::form_control.  A
    // textarea value is flattened to one line here because the engine treats
    // `white-space: pre-wrap` as `normal` (see computed_style.h).
    std::unique_ptr<LayoutBox> BuildFormControl(dom::Element& element, float containing_width)
    {
      const FormControlKind kind = ClassifyFormControl(element);
      // §15.3.10 gives input[type=hidden] appearance:none and the UA sheet
      // display:none, so it generates no box.  Classified in code as well,
      // because the `type` attribute is ASCII case-insensitive (the UA sheet's
      // selector is not): an upper-case TYPE=HIDDEN must not become a widget.
      if (kind == FormControlKind::kHidden || kind == FormControlKind::kNone) {
        return nullptr;
      }

      auto box = CreateElementBox(element);
      ResolveBoxEdges(*box, containing_width);
      SetFormControlState(*box, kind);

      // Default widget chrome (border, background, padding) comes from the UA
      // stylesheet, so author declarations override it through the cascade.
      // It must not be re-applied here: `border: none` is a valid author
      // choice (baidu.com's search textarea), and a hardcoded default cannot
      // distinguish it from "not specified".

      const float border_padding_w =
          box->border_left + box->border_right + box->padding_left + box->padding_right;
      const float border_padding_h =
          box->border_top + box->border_bottom + box->padding_top + box->padding_bottom;
      // "One line high" for the one-line widgets (§15.5.6 requires a text
      // control's used line-height to be no smaller than `normal`), following
      // the engine's line box convention of 1.2 * font-size.
      const float line_h = std::max(1.0f, box->style.font_size * 1.2f);

      float content_height = line_h;
      std::string text;
      float content_width =
          ControlContentWidth(element, box->style, registry, kind, border_padding_w, &text);
      switch (kind) {
      case FormControlKind::kCheckbox:
      case FormControlKind::kRadio:
        // §15.5.10: a native box of its own size, with the tick / dot painted
        // inside it.  Stated as a border-box size (see form_control.h).
        content_height = std::max(0.0f, kCheckboxBoxSize - border_padding_h);
        break;
      case FormControlKind::kRange:
        // §15.5.8: an inline-block slider; the track and thumb are painted.
        content_height = std::max(0.0f, kRangeHeightEm * box->style.font_size - border_padding_h);
        // The value is clamped and step-aligned by the value sanitization
        // algorithm, so e.g. min=10 max=20 value=99 shows "20".
        text = html::InputValue(element);
        break;
      case FormControlKind::kColor:
        // §15.5.9: a colour well, painted from the element's value.
        content_height = std::max(0.0f, kColorWellHeight - border_padding_h);
        // The sanitized simple colour ("#rrggbb", lowercase) is the visible
        // value until the colour well is painted.
        text = html::InputValue(element);
        break;
      case FormControlKind::kText: {
        // The current (sanitized) value: an <input type=number value=abc>
        // reads as empty, a URL is trimmed, and so on.
        text = html::InputValue(element);
        // §15.5.6: a password state shows bullets instead of the value.
        if (base::AsciiEqualsIgnoreCase(std::string(element.GetAttribute("type").value_or("")),
                                        "password")) {
          text = MaskPasswordValue(text);
        }
        break;
      }
      case FormControlKind::kTextArea: {
        const int rows = FieldSizeAttribute(element, "rows").value_or(kDefaultTextAreaRows);
        content_height = static_cast<float>(rows) * box->style.line_height;
        text = CollapseWhitespace(element.TextContent());
        break;
      }
      case FormControlKind::kSelect: {
        const std::optional<int> display_size = FieldSizeAttribute(element, "size");
        // A list box shows `size` rows, or four when the attribute is absent or
        // invalid; a drop-down box is one row (the popup itself is NOT
        // IMPLEMENTED).  A `multiple` select is a list box, and this engine has
        // no multi-select popup, so it is one here even at a display size of 1.
        const int declared_size = display_size.value_or(kDefaultSelectDisplaySize);
        const bool list_box = declared_size > 1 || element.HasAttribute("multiple");
        const int rows =
            list_box ? display_size.value_or(kDefaultListBoxRows) : kDefaultSelectDisplaySize;
        content_height = static_cast<float>(rows) * box->style.line_height;
        break;
      }
      case FormControlKind::kButton:
      case FormControlKind::kFile:
        break;
      case FormControlKind::kNone:
      case FormControlKind::kHidden:
        return nullptr; // unreachable: handled above
      }

      if (HasSpecifiedWidth(box->style)) {
        content_width = SpecToContent(
            box->style.width.value(), containing_width, border_padding_w, box->style.box_sizing);
      }
      box->width = std::max(0.0f, content_width) + border_padding_w;

      if (box->style.height.has_value() && !box->style.height.value().percent) {
        content_height = std::max(content_height,
                                  SpecToContent(box->style.height.value(),
                                                containing_width,
                                                border_padding_h,
                                                box->style.box_sizing));
      }
      if (box->style.min_height.has_value()) {
        const style::SizeSpec& spec = box->style.min_height.value();
        if (!spec.percent) {
          content_height = std::max(
              content_height,
              SpecToContent(spec, containing_width, border_padding_h, box->style.box_sizing));
        }
      }
      box->height = std::max(0.0f, content_height) + border_padding_h;
      box->x = box->margin_left;
      box->y = box->margin_top;

      // The hint text a text control shows while empty.
      bool is_placeholder = false;
      if ((kind == FormControlKind::kText || kind == FormControlKind::kTextArea) && text.empty()) {
        text = PlaceholderFor(element);
        is_placeholder = !text.empty();
      }
      // Text and textarea controls always get a run -- an empty value has a
      // zero-width run -- so the focused caret geometry (and therefore the
      // input method) exists before the first character is typed.  Without
      // the empty run an empty field had no caret and Qt kept the IME
      // disabled, making Chinese/Japanese/Korean input impossible.
      const bool caret_control =
          kind == FormControlKind::kText || kind == FormControlKind::kTextArea;
      if (!text.empty() || caret_control) {
        TextRun run;
        run.text = text;
        run.font_family = box->style.font_family;
        run.font_weight = box->style.font_weight;
        run.font_italic = box->style.font_italic;
        run.font_size = box->style.font_size;
        // The box origin carries its margins; content starts inside the
        // border+padding.  Run coordinates must be global (the box origin
        // offset is included), matching how the painter draws runs.
        run.x = box->x + box->border_left + box->padding_left;
        run.y = box->y + box->border_top + box->padding_top;
        run.color = is_placeholder ? css::Color{160, 160, 160, 255}
                                   : box->style.color.value_or(css::Color{0, 0, 0, 255});
        run.visible = box->style.visibility != style::Visibility::kHidden;
        run.width = MeasureTextWidth(
            registry, run.font_family, run.font_weight, run.font_italic, run.text, run.font_size);
        if (kind == FormControlKind::kButton) {
          const float spare = std::max(0.0f, content_width - run.width);
          if (box->style.text_align == style::TextAlign::kCenter) {
            run.x += spare / 2;
          } else if (box->style.text_align == style::TextAlign::kRight) {
            run.x += spare;
          }
          run.y += std::max(0.0f, content_height - run.font_size) / 2;
        }
        run.element = &element;
        Line line;
        line.height = line_h;
        line.runs.push_back(std::move(run));
        box->lines.push_back(std::move(line));
      }
      return box;
    }

