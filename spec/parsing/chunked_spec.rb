require File.expand_path(File.dirname(__FILE__) + '/../spec_helper.rb')

describe "Chunked parser" do
  before(:all) do
    @final = [{"abc" => 123}, {"def" => 456}]
  end

  before(:each) do
    @callback = lambda { |hash|
      # no-op
    }
    @parser = Yajl::Parser.new
    @parser.on_parse_complete = @callback
  end

  it "should parse a single chunk" do
    expect(@callback).to receive(:call).with(@final)
    @parser << '[{"abc": 123},{"def": 456}]'
  end

  it "should parse a single chunk, 3 times" do
    expect(@callback).to receive(:call).with(@final).exactly(3).times
    @parser << '[{"abc": 123},{"def": 456}]'
    @parser << '[{"abc": 123},{"def": 456}]'
    @parser << '[{"abc": 123},{"def": 456}]'
  end

  it "should parse in two chunks" do
    expect(@callback).to receive(:call).with(@final)
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}]'
  end

  it "should parse in 2 chunks, twice" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}]'
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}]'
  end

  it "should parse 2 JSON strings, in 3 chunks" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser << '[{"abc": 123},'
    @parser << '{"def": 456}][{"abc": 123},{"def":'
    @parser << ' 456}]'
  end

  it "should parse 2 JSON strings in 1 chunk" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser << '[{"abc": 123},{"def": 456}][{"abc": 123},{"def": 456}]'
  end

  it "should parse 2 JSON strings from an IO" do
    expect(@callback).to receive(:call).with(@final).exactly(2).times
    @parser.parse(StringIO.new('[{"abc": 123},{"def": 456}][{"abc": 123},{"def": 456}]'))
  end

  it "should parse a JSON string an IO and fire callback once" do
    expect(@callback).to receive(:call).with(@final)
    @parser.parse(StringIO.new('[{"abc": 123},{"def": 456}]'))
  end

  it "should parse twitter_stream.json and fire callback 430 times" do
    path = File.expand_path(File.dirname(__FILE__) + '/../../benchmark/subjects/twitter_stream.json')
    json = File.new(path, 'r')
    expect(@callback).to receive(:call).exactly(430).times
    expect {
      @parser.parse(json)
    }.not_to raise_error
  end

  it "should parse twitter_stream.json and fire callback 430 times, with a block as the callback" do
    path = File.expand_path(File.dirname(__FILE__) + '/../../benchmark/subjects/twitter_stream.json')
    json = File.new(path, 'r')
    expect(@callback).to receive(:call).exactly(0).times
    @parser.on_parse_complete = nil
    expect {
      times = 0
      @parser.parse(json) do |hsh|
        times += 1
      end
      expect(times).to eql(430)
    }.not_to raise_error
  end

  it "should raise a Yajl::ParseError error if multiple JSON strings were found when no on_parse_complete callback assigned" do
    path = File.expand_path(File.dirname(__FILE__) + '/../../benchmark/subjects/twitter_stream.json')
    json = File.new(path, 'r')
    @parser.on_parse_complete = nil
    expect(@callback).to receive(:call).exactly(0).times
    expect {
      @parser.parse(json)
    }.to raise_error(Yajl::ParseError)
  end

  it "should keep parsing after GC compaction moves the parser between chunks" do
    skip "no GC.compact on this Ruby" unless GC.respond_to?(:compact)
    results = []
    # Held only by another object, so that compaction is free to move it.
    holder = Object.new
    holder.instance_variable_set(:@parser, Yajl::Parser.new)
    holder.instance_variable_get(:@parser).on_parse_complete = lambda { |obj| results << obj }
    holder.instance_variable_get(:@parser) << '[{"abc": 123},'
    begin
      if GC.respond_to?(:verify_compaction_references)
        begin
          GC.verify_compaction_references(expand_heap: true, toward: :empty)
        rescue ArgumentError
          GC.verify_compaction_references(toward: :empty)
        end
      else
        GC.compact
      end
    rescue NotImplementedError
      skip "GC compaction isn't supported on this platform"
    end
    holder.instance_variable_get(:@parser) << '{"def": 456}]'
    expect(results).to eq([@final])
  end
end
